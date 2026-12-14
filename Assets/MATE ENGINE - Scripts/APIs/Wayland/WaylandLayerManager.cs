using System;
using System.Collections;
using System.Collections.Generic;
using System.IO;
using System.Net.Sockets;
using System.Runtime.InteropServices;
using System.Text;
using Unity.Collections;
using UnityEngine;
using UnityEngine.Rendering;

/// <summary>
/// Window backend for native Wayland via wlr-layer-shell. The layer surface itself is created by
/// libmatelayer.so (Plugins/WaylandLayerShell), which launch.sh preloads.
/// Wayland hides other clients' windows, so window enumeration returns nothing.
/// </summary>
public class WaylandLayerManager : IWindowManagerImplementation
{
    private const string Lib = "libmatelayer.so";

    [DllImport(Lib)] private static extern int ml_is_active();
    [DllImport(Lib)] private static extern void ml_set_position(int x, int y);
    [DllImport(Lib)] private static extern void ml_get_position(out int x, out int y);
    [DllImport(Lib)] private static extern void ml_set_size(int w, int h);
    [DllImport(Lib)] private static extern void ml_get_size(out int w, out int h);
    [DllImport(Lib)] private static extern void ml_set_topmost(int topmost);
    [DllImport(Lib)] private static extern void ml_set_dragging(int dragging);
    [DllImport(Lib)] private static extern void ml_set_cursor(int shape);
    [DllImport(Lib)] private static extern void ml_set_input_rects(int[] rects, int count);
    [DllImport(Lib)] private static extern int ml_get_pointer(out int x, out int y);
    [DllImport(Lib)] private static extern uint ml_get_buttons();
    [DllImport(Lib)] private static extern int ml_monitor_count();
    [DllImport(Lib)] private static extern int ml_get_monitor(int index, out int x, out int y, out int w, out int h);

    // wp_cursor_shape_device_v1.shape
    public const int CursorDefault = 1;
    public const int CursorGrab = 16;
    public const int CursorGrabbing = 17;

    /// <summary>Returns null unless launched in layer-shell mode and the surface was created.</summary>
    public static WaylandLayerManager TryCreate()
    {
        if (Environment.GetEnvironmentVariable("MATE_LAYER_SHELL") != "1") return null;
        try
        {
            if (ml_is_active() != 0) return new WaylandLayerManager();
            Debug.LogError("Layer-shell mode requested, but the compositor did not provide a layer surface.");
        }
        catch (DllNotFoundException e)
        {
            Debug.LogError("libmatelayer.so not loaded: " + e.Message);
        }
        return null;
    }

    private bool _dragging;
    public bool IsDragging
    {
        get => _dragging;
        set
        {
            _dragging = value;
            ml_set_dragging(value ? 1 : 0);
            if (!value) _nextInputUpdate = 0f;   // refresh the region right after a drag
        }
    }

    public void SetCursor(int shape) => ml_set_cursor(shape);

    public void SetWindowPosition(Vector2Int position)
    {
        if (!_dragging) ml_set_position(position.x, position.y);
    }

    public Vector2Int GetWindowPosition()
    {
        ml_get_position(out var x, out var y);
        return new Vector2Int(x, y);
    }

    public void SetWindowSize(Vector2Int size)
    {
        if (size.x <= 0 || size.y <= 0) return;
        Screen.SetResolution(size.x, size.y, FullScreenMode.Windowed);
        ml_set_size(size.x, size.y);
    }

    public Vector2Int GetWindowSize(IntPtr window)
    {
        ml_get_size(out var w, out var h);
        return new Vector2Int(w, h);
    }

    public bool GetWindowRect(IntPtr window, out RectInt rect)
    {
        rect = new RectInt();
        if (window != IntPtr.Zero && window != WindowManager.Instance.UnityWindow) return false;
        var pos = GetWindowPosition();
        var size = GetWindowSize(window);
        rect = new RectInt(pos.x, pos.y, size.x, size.y);
        return true;
    }

    public Vector2Int GetMousePosition()
    {
        // Wayland only reports the pointer while it is over us. Hyprland's IPC fills the gap.
        if (ml_get_pointer(out var x, out var y) == 0 && TryHyprlandCursor(out var global))
            return global;
        return new Vector2Int(x, y);
    }

    public bool GetMouseButton(KeyCode button)
    {
        int bit = button - KeyCode.Mouse0;
        return bit >= 0 && bit < 3 && (ml_get_buttons() & (1u << bit)) != 0;
    }

    private static bool TryHyprlandCursor(out Vector2Int position)
    {
        position = default;
        var signature = Environment.GetEnvironmentVariable("HYPRLAND_INSTANCE_SIGNATURE");
        var runtime = Environment.GetEnvironmentVariable("XDG_RUNTIME_DIR");
        if (string.IsNullOrEmpty(signature) || string.IsNullOrEmpty(runtime)) return false;
        try
        {
            using var socket = new Socket(AddressFamily.Unix, SocketType.Stream, ProtocolType.Unspecified);
            socket.ReceiveTimeout = socket.SendTimeout = 20;
            socket.Connect(new UnixDomainSocketEndPoint(Path.Combine(runtime, "hypr", signature, ".socket.sock")));
            socket.Send(Encoding.ASCII.GetBytes("cursorpos"));
            var buffer = new byte[64];
            var parts = Encoding.ASCII.GetString(buffer, 0, socket.Receive(buffer)).Split(',');
            if (parts.Length != 2 || !int.TryParse(parts[0], out var x) || !int.TryParse(parts[1], out var y))
                return false;
            position = new Vector2Int(x, y);
            return true;
        }
        catch (Exception)
        {
            return false;
        }
    }

    public List<(IntPtr Id, RectInt Rect)> GetAllMonitors()
    {
        var result = new List<(IntPtr, RectInt)>();
        for (int i = 0; i < ml_monitor_count(); i++)
            if (ml_get_monitor(i, out var x, out var y, out var w, out var h) != 0)
                result.Add(((IntPtr)(i + 1), new RectInt(x, y, w, h)));
        return result;
    }

    public Vector2Int GetTotalDisplaySize()
    {
        var total = Vector2Int.zero;
        foreach (var (_, r) in GetAllMonitors())
            total = Vector2Int.Max(total, new Vector2Int(r.xMax, r.yMax));
        return total;
    }

    public void CenterOnScreen()
    {
        var monitors = GetAllMonitors();
        if (monitors.Count == 0) return;
        var m = monitors[0].Rect;
        var size = GetWindowSize(IntPtr.Zero);
        ml_set_position(m.x + (m.width - size.x) / 2, m.y + (m.height - size.y) / 2);
    }

    public void SetTopmost(bool topmost) => ml_set_topmost(topmost ? 1 : 0);

    private const int InputAlphaThreshold = 10;      // 0..255
    private const float InputIdleInterval = 0.05f;   // 20 Hz away from the avatar
    private const float InputHoverInterval = 1f / 30f;

    private RenderTexture _inputFull, _inputSmall;
    private int _inputScale;
    private float _nextInputUpdate;
    private int[] _lastInputRects = Array.Empty<int>();
    private int _lastInputLength;
    private Vector2Int _lastInputSurface;

    /// <summary>
    /// Keeps transparent pixels click-through by reading back the rendered alpha at reduced
    /// resolution and turning opaque runs into the surface's input region. Runs are merged into
    /// vertical bands, and the region is only sent when it actually changed.
    /// </summary>
    public IEnumerator UpdateInputRegion()
    {
        var endOfFrame = new WaitForEndOfFrame();
        var rects = new List<int>();

        while (true)
        {
            yield return endOfFrame;
            if (_dragging || Time.unscaledTime < _nextInputUpdate) continue;

            // The compositor asks for the region before the pointer arrives, so it has to stay
            // fresh while idle too; hovering just makes it react faster.
            bool hover = ml_get_pointer(out _, out _) != 0;
            _nextInputUpdate = Time.unscaledTime + (hover ? InputHoverInterval : InputIdleInterval);

            int w = Screen.width, h = Screen.height;
            if (w < 2 || h < 2) continue;

            int scale = InputScale(w, h);
            if (_inputFull == null || _inputFull.width != w || _inputFull.height != h || _inputScale != scale)
            {
                ReleaseInputTextures();
                _inputFull = new RenderTexture(w, h, 0, RenderTextureFormat.ARGB32);
                _inputSmall = new RenderTexture((w + scale - 1) / scale, (h + scale - 1) / scale, 0,
                        RenderTextureFormat.ARGB32);
                _inputScale = scale;
                _lastInputSurface = Vector2Int.zero;   // force a send in the new size
            }

            // CaptureScreenshotIntoRenderTexture always fills the whole screen, so downsample first;
            // the readback (and the scan below) then works on ~1/16 of the pixels.
            ScreenCapture.CaptureScreenshotIntoRenderTexture(_inputFull);
            Graphics.Blit(_inputFull, _inputSmall);
            var request = AsyncGPUReadback.Request(_inputSmall, 0, TextureFormat.RGBA32);
            yield return new WaitUntil(() => request.done);
            if (request.hasError || _dragging) continue;

            ml_get_size(out int surfaceW, out int surfaceH);
            BuildRects(request.GetData<Color32>(), request.width, request.height,
                    surfaceW, surfaceH, rects);

            if (surfaceW == _lastInputSurface.x && surfaceH == _lastInputSurface.y &&
                SameRects(rects, _lastInputRects, _lastInputLength))
                continue;
            _lastInputSurface = new Vector2Int(surfaceW, surfaceH);

            if (_lastInputRects.Length < rects.Count)
                _lastInputRects = new int[Mathf.NextPowerOfTwo(rects.Count)];
            rects.CopyTo(_lastInputRects);
            _lastInputLength = rects.Count;
            ml_set_input_rects(_lastInputRects, rects.Count / 4);
        }
    }

    private void ReleaseInputTextures()
    {
        if (_inputFull != null) { _inputFull.Release(); UnityEngine.Object.Destroy(_inputFull); _inputFull = null; }
        if (_inputSmall != null) { _inputSmall.Release(); UnityEngine.Object.Destroy(_inputSmall); _inputSmall = null; }
    }

    /// <summary>Keeps the readback around 100-200k cells: 4 px at 1080p, 8 px at 4K.</summary>
    private static int InputScale(int w, int h)
        => Mathf.Clamp(Mathf.CeilToInt(Mathf.Sqrt(w * (float)h / 160000f)), 2, 8);

    private static bool SameRects(List<int> rects, int[] last, int lastLength)
    {
        if (rects.Count != lastLength) return false;
        for (int i = 0; i < rects.Count; i++)
            if (rects[i] != last[i]) return false;
        return true;
    }

    private static void BuildRects(NativeArray<Color32> pixels, int w, int h,
            int surfaceW, int surfaceH, List<int> rects)
    {
        float sx = (float)surfaceW / w, sy = (float)surfaceH / h;
        rects.Clear();
        var runs = new List<(int Start, int End)>(64);
        var bandRuns = new List<(int Start, int End)>(64);
        int bandTop = 0;
        bool haveBand = false;
        bool flip = !SystemInfo.graphicsUVStartsAtTop;   // OpenGL readback rows run bottom-up
        int threshold = InputAlphaThreshold;

        for (int y = 0; y < h; y++)
        {
            int row = flip ? h - 1 - y : y;
            int baseIndex = row * w;
            runs.Clear();
            for (int x = 0; x < w;)
            {
                if (pixels[baseIndex + x].a <= threshold) { x++; continue; }
                int start = x;
                while (x < w && pixels[baseIndex + x].a > threshold) x++;
                int x0 = Mathf.Clamp(Mathf.FloorToInt(start * sx), 0, surfaceW);
                int x1 = Mathf.Clamp(Mathf.CeilToInt(x * sx), 0, surfaceW);
                if (x1 <= x0) continue;
                // Surface-pixel rounding can close the gap between two runs; merge them.
                if (runs.Count > 0 && x0 <= runs[runs.Count - 1].End)
                    runs[runs.Count - 1] = (runs[runs.Count - 1].Start, Mathf.Max(runs[runs.Count - 1].End, x1));
                else
                    runs.Add((x0, x1));
            }

            if (runs.Count == 0)
            {
                if (haveBand) { FlushBand(bandTop, y); haveBand = false; }
                continue;
            }
            if (!haveBand)
            {
                bandRuns.Clear();
                bandRuns.AddRange(runs);
                bandTop = y;
                haveBand = true;
                continue;
            }
            if (runs.Count == bandRuns.Count)
            {
                bool same = true;
                for (int i = 0; i < runs.Count; i++)
                    if (runs[i] != bandRuns[i]) { same = false; break; }
                if (same) continue;   // same shape as the row above: grow the band
            }
            FlushBand(bandTop, y);
            bandRuns.Clear();
            bandRuns.AddRange(runs);
            bandTop = y;
        }
        if (haveBand) FlushBand(bandTop, h);

        void FlushBand(int topRows, int bottomRows)
        {
            int ys = Mathf.Clamp(Mathf.FloorToInt(topRows * sy), 0, surfaceH);
            int ye = Mathf.Clamp(Mathf.CeilToInt(bottomRows * sy), 0, surfaceH);
            if (ye <= ys) return;
            for (int i = 0; i < bandRuns.Count; i++)
            {
                rects.Add(bandRuns[i].Start);
                rects.Add(ys);
                rects.Add(bandRuns[i].End - bandRuns[i].Start);
                rects.Add(ye - ys);
            }
        }
    }

    // Everything below needs knowledge of other clients' windows, which Wayland does not expose.
    public int GetWindowPid(IntPtr window) => -1;
    public List<IntPtr> FindWindowsByPid(int targetPid) => new() { (IntPtr)1 };
    public List<IntPtr> GetAllWindows() => new();
    public List<IntPtr> GetClientStackingList() => new();
    public bool IsWindowVisible(IntPtr window) => window == WindowManager.Instance.UnityWindow;
    public bool IsWindowFullscreen(IntPtr window) => false;
    public bool IsWindowMaximized(IntPtr window) => false;
    public bool IsDesktop(IntPtr window) => false;
    public bool IsDock(IntPtr window) => false;
    public string GetClassName(IntPtr window) => "";
    public void HideFromTaskbar(bool reallyHide) { }   // layer surfaces are never listed
    public void SetWindowBorderless(bool value) { }    // layer surfaces have no decorations
    public void SetWindowType(WindowType type) { }
    public void SetXUnityWindow(IntPtr unityWindow) { }
    public void SetSnapedWindow(IntPtr window) { }
}
