using System;
using System.Collections;
using System.Collections.Generic;
using System.Runtime.InteropServices;
using System.Text;
using Unity.Collections;
using UnityEngine;
using UnityEngine.Rendering;

/// <summary>
/// Window backend for native Wayland via wlr-layer-shell. The layer surface itself is created by
/// libmatelayer.so (Plugins/WaylandLayerShell), which launch.sh preloads.
/// Other windows, docks and screen colors come from the shim's compositor IPC and screen capture.
/// </summary>
public class WaylandLayerManager
{
    private const string Lib = "libmatelayer.so";

    private const int WinVisible = 1;
    private const int WinFullscreen = 2;
    private const int WinMaximized = 4;
    private const int WinDesktop = 8;
    private const int WinDock = 16;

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
    [DllImport(Lib)] private static extern int ml_window_count();
    [DllImport(Lib)] private static extern int ml_window_list([Out] long[] handles, int max);
    [DllImport(Lib)] private static extern int ml_window_info(long handle, out int pid,
            out int x, out int y, out int w, out int h, out int flags);
    [DllImport(Lib)] private static extern int ml_window_class(long handle, [Out] byte[] buf, int len);
    [DllImport(Lib)] private static extern void ml_set_monitor_sitting(int enabled);
    [DllImport(Lib)] private static extern int ml_global_cursor(out int x, out int y);
    [DllImport(Lib)] private static extern int ml_screen_sample(int[] rects, int count, float[] rgb);

    private static readonly int OwnPid = System.Diagnostics.Process.GetCurrentProcess().Id;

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
            if (ml_is_active() != 0)
            {
                var manager = new WaylandLayerManager();
                manager.EnsureAvatarSurfaceSize();
                return manager;
            }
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

    /// <summary>
    /// The avatar turns sideways while sitting on a window, so a square or narrow surface
    /// cuts the pose off at the buffer edge. Keep the rendered surface at least 4:3;
    /// the camera keeps the same vertical framing, so the avatar does not change size.
    /// </summary>
    private static Vector2Int ExpandSurfaceSize(Vector2Int size)
    {
        int minWidth = (size.y * 4 + 2) / 3;
        if (size.x < minWidth) size.x = minWidth;
        return size;
    }

    private void EnsureAvatarSurfaceSize()
    {
        ml_get_size(out var w, out var h);
        if (w > 0 && h > 0) SetWindowSize(new Vector2Int(w, h));
    }

    public void SetWindowSize(Vector2Int size)
    {
        if (size.x <= 0 || size.y <= 0) return;
        size = ExpandSurfaceSize(size);
        ml_get_size(out var curW, out var curH);
        if (curW == size.x && curH == size.y) return;
        if (!_dragging)
        {
            var pos = GetWindowPosition();
            ml_set_position(pos.x + (curW - size.x) / 2, pos.y + (curH - size.y) / 2);
        }
        Screen.SetResolution(size.x, size.y, FullScreenMode.Windowed);
        ml_set_size(size.x, size.y);
    }

    public Vector2Int GetWindowSize(IntPtr window)
    {
        if (window == IntPtr.Zero || window == WindowManager.Instance.UnityWindow)
        {
            ml_get_size(out var w, out var h);
            return new Vector2Int(w, h);
        }
        if (GetInfo(window, out _, out _, out _, out var iw, out var ih, out _))
            return new Vector2Int(iw, ih);
        return Vector2Int.zero;
    }

    public bool GetWindowRect(IntPtr window, out RectInt rect)
    {
        rect = new RectInt();
        if (window == IntPtr.Zero || window == WindowManager.Instance.UnityWindow)
        {
            var pos = GetWindowPosition();
            var size = GetWindowSize(window);
            rect = new RectInt(pos.x, pos.y, size.x, size.y);
            return true;
        }
        if (!GetInfo(window, out _, out var x, out var y, out var w, out var h, out _))
            return false;
        rect = new RectInt(x, y, w, h);
        return true;
    }

    public Vector2Int GetMousePosition()
    {
        // Wayland only reports the pointer while it is over us. The shim fills the gap via IPC.
        if (ml_get_pointer(out var x, out var y) == 0 &&
            ml_global_cursor(out var gx, out var gy) != 0)
            return new Vector2Int(gx, gy);
        return new Vector2Int(x, y);
    }

    public bool GetMouseButton(KeyCode button)
    {
        int bit = button - KeyCode.Mouse0;
        return bit >= 0 && bit < 3 && (ml_get_buttons() & (1u << bit)) != 0;
    }

    /// <summary>Samples the average color of global-desktop rects. Calls are pipelined by the shim.</summary>
    public static bool TrySampleScreen(int[] rects, int count, float[] rgb)
        => ml_screen_sample(rects, count, rgb) != 0;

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
            ml_get_size(out int surfaceW, out int surfaceH);
            if (surfaceW != w || surfaceH != h) continue;   // wait for a resize to finish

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

    private static void SyncMonitorSitting()
    {
        bool enabled = false;
        var s = SaveLoadHandler.Instance;
        if (s != null && s.data != null) enabled = s.data.allowHyprlandMonitorSitting;
        ml_set_monitor_sitting(enabled ? 1 : 0);
    }

    private static List<IntPtr> GetWindowHandles()
    {
        SyncMonitorSitting();
        int count = ml_window_count();
        var result = new List<IntPtr>();
        if (count <= 0) return result;
        int cap = count + 8;
        while (true)
        {
            var buf = new long[cap];
            int n = ml_window_list(buf, cap);
            if (n < cap || cap >= 4096)
            {
                for (int i = 0; i < n; i++) result.Add(new IntPtr(buf[i]));
                return result;
            }
            cap *= 2;
        }
    }

    private static bool GetInfo(IntPtr window, out int pid, out int x, out int y,
            out int w, out int h, out int flags)
    {
        pid = -1; x = y = w = h = flags = 0;
        if (window == IntPtr.Zero) return false;
        return ml_window_info(window.ToInt64(), out pid, out x, out y, out w, out h, out flags) != 0;
    }

    public int GetWindowPid(IntPtr window)
    {
        if (window == WindowManager.Instance.UnityWindow) return OwnPid;
        return GetInfo(window, out var pid, out _, out _, out _, out _, out _) ? pid : -1;
    }

    public List<IntPtr> FindWindowsByPid(int targetPid)
    {
        var result = new List<IntPtr>();
        if (targetPid == OwnPid) result.Add(WindowManager.Instance.UnityWindow);
        foreach (var window in GetWindowHandles())
            if (GetInfo(window, out var pid, out _, out _, out _, out _, out _) && pid == targetPid)
                result.Add(window);
        return result;
    }

    public List<IntPtr> GetAllWindows() => GetWindowHandles();

    public List<IntPtr> GetClientStackingList() => GetWindowHandles();

    public bool IsWindowVisible(IntPtr window)
    {
        if (window == WindowManager.Instance.UnityWindow) return true;
        if (window == IntPtr.Zero) return false;
        return GetInfo(window, out _, out _, out _, out _, out _, out var flags) && (flags & WinVisible) != 0;
    }

    public bool IsWindowFullscreen(IntPtr window)
    {
        if (window == WindowManager.Instance.UnityWindow) return false;
        return GetInfo(window, out _, out _, out _, out _, out _, out var flags) && (flags & WinFullscreen) != 0;
    }

    public bool IsWindowMaximized(IntPtr window)
    {
        if (window == WindowManager.Instance.UnityWindow) return false;
        return GetInfo(window, out _, out _, out _, out _, out _, out var flags) && (flags & WinMaximized) != 0;
    }

    public bool IsDesktop(IntPtr window)
    {
        if (window == WindowManager.Instance.UnityWindow) return false;
        return GetInfo(window, out _, out _, out _, out _, out _, out var flags) && (flags & WinDesktop) != 0;
    }

    public bool IsDock(IntPtr window)
    {
        if (window == WindowManager.Instance.UnityWindow) return false;
        return GetInfo(window, out _, out _, out _, out _, out _, out var flags) && (flags & WinDock) != 0;
    }

    public string GetClassName(IntPtr window)
    {
        if (window == WindowManager.Instance.UnityWindow) return "";
        var buf = new byte[128];
        int n = ml_window_class(window.ToInt64(), buf, buf.Length);
        if (n <= 0) return "";
        if (n > buf.Length - 1) n = buf.Length - 1;
        return Encoding.UTF8.GetString(buf, 0, n);
    }

}
