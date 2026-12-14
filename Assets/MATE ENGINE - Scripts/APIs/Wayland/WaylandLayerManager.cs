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
        set { _dragging = value; ml_set_dragging(value ? 1 : 0); }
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

    /// <summary>
    /// Keeps transparent pixels click-through by reading back the rendered alpha at reduced
    /// resolution and turning opaque runs into the surface's input region.
    /// </summary>
    public IEnumerator UpdateInputRegion()
    {
        const int scale = 4;
        var endOfFrame = new WaitForEndOfFrame();
        RenderTexture full = null, small = null;
        var rects = new List<int>();
        float next = 0f;

        while (true)
        {
            yield return endOfFrame;
            if (_dragging || Time.unscaledTime < next) continue;
            next = Time.unscaledTime + 0.1f;

            int w = Screen.width, h = Screen.height;
            if (w < scale || h < scale) continue;
            if (full == null || full.width != w || full.height != h)
            {
                if (full != null) { full.Release(); small.Release(); }
                full = new RenderTexture(w, h, 0, RenderTextureFormat.ARGB32);
                small = new RenderTexture(w / scale, h / scale, 0, RenderTextureFormat.ARGB32);
            }
            ScreenCapture.CaptureScreenshotIntoRenderTexture(full);
            Graphics.Blit(full, small);
            var request = AsyncGPUReadback.Request(small, 0, TextureFormat.RGBA32);
            yield return new WaitUntil(() => request.done);
            if (request.hasError || _dragging) continue;

            BuildRects(request.GetData<Color32>(), request.width, request.height, rects);
            ml_set_input_rects(rects.ToArray(), rects.Count / 4);
        }
    }

    private void BuildRects(NativeArray<Color32> pixels, int w, int h, List<int> rects)
    {
        ml_get_size(out var surfaceW, out var surfaceH);
        float sx = (float)surfaceW / w, sy = (float)surfaceH / h;
        rects.Clear();
        for (int row = 0; row < h; row++)
        {
            // Readback rows run bottom-up on OpenGL; surface coordinates run top-down.
            int y = SystemInfo.graphicsUVStartsAtTop ? row : h - 1 - row;
            for (int x = 0; x < w; x++)
            {
                if (pixels[row * w + x].a <= 10) continue;
                int start = x;
                while (x < w && pixels[row * w + x].a > 10) x++;
                rects.Add(Mathf.FloorToInt(start * sx));
                rects.Add(Mathf.FloorToInt(y * sy));
                rects.Add(Mathf.CeilToInt((x - start) * sx));
                rects.Add(Mathf.CeilToInt(sy));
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
