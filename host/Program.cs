using System.Diagnostics;
using System.Drawing.Imaging;
using System.IO.MemoryMappedFiles;
using System.Runtime.InteropServices;
using System.Text.Json;
using Vortice.Direct3D11;
using Vortice.DXGI;
using Microsoft.Web.WebView2.Core;
using Microsoft.Web.WebView2.WinForms;

internal static class Program
{
    [STAThread]
    private static void Main(string[] args)
    {
        if (args.Length != 1 || !int.TryParse(args[0], out int parentId)) return;
        // Wait on an actual process handle independently of the WinForms UI thread.
        // This also covers crashes and abnormal exits when the render worker stops.
        using var game = Process.GetProcessById(parentId);
        var watchdog = new Thread(() => { game.WaitForExit(); Environment.Exit(0); }) { IsBackground = true };
        watchdog.Start();
        Application.SetHighDpiMode(HighDpiMode.DpiUnaware);
        Application.EnableVisualStyles();
        Application.SetCompatibleTextRenderingDefault(false);
        try { Application.Run(new BrowserHost(parentId)); }
        catch (Exception error) { File.AppendAllText(Path.Combine(AppContext.BaseDirectory, "browser-host.log"), $"{DateTime.Now:O} {error}\n"); }
    }
}

internal sealed class BrowserHost : Form
{
    [DllImport("user32.dll")] private static extern nint GetForegroundWindow();
    private const int FrameWidth = 1024, FrameHeight = 1976, HeaderBytes = 4096;
    private const int ToolbarHeight = 50, VisualWidth = 512, VisualHeight = 988;
    private const int InputWriteOffset = 28, InputReadOffset = 32, InputCapacity = 128, InputEventSize = 24;
    private const int FrameBytes = FrameWidth * FrameHeight * 4;
    private const int ToolbarPixels = ToolbarHeight * 2, LandscapeToolbarPitch = 512, ToolbarBytes = LandscapeToolbarPitch * FrameHeight;
    private const int ToolbarRevisionOffset = 3240;
    private const int StatusOffset = 24, EnabledOffset = 4, SequenceOffset = 16, BackgroundAudioOffset = 36, DesiredOrientationOffset = 40, FrameOrientationOffset = 44;
    private const int FrameFullscreenOffset = 48;
    private volatile int orientation;
    private volatile bool pageFullscreen;
    private int VisibleToolbarHeight => pageFullscreen ? 0 : ToolbarHeight;
    private int ViewportWidth => orientation == 0 ? VisualWidth : VisualHeight;
    private int ViewportHeight => orientation == 0 ? VisualHeight : VisualWidth;
    private int ContentWidth => ViewportWidth * 2;
    private readonly Process parent;
    private readonly MemoryMappedFile mapping;
    private readonly MemoryMappedViewAccessor frame;
    private readonly Mutex frameMutex;
    private readonly WebView2 web = new() { Dock = DockStyle.Fill };
    private readonly Panel toolbar = new() { Dock = DockStyle.Top, Height = ToolbarHeight };
    private WindowFrameCapture? wgc;
    private ID3D11Texture2D? staging;
    private bool useWgc = true;
    private bool captureRunning;
    private long nextGpuCapture;
    private bool suspendPending;
    private bool suspendAttempted;
    private SharedGpuSink? gpuSink;
    private readonly bool profile = Environment.GetEnvironmentVariable("BROWSER_PROFILE") == "1" || File.Exists(Path.Combine(AppContext.BaseDirectory,"profile.flag"));
    private double inputDispatchMs; private long inputDispatchCount;
    private long lastWgcTimestamp;
    private int wgcCount;
    private bool wgcSizeLogged;
    private double wgcReadbackMs;
    private readonly double[] captureGaps = new double[120];
    private int captureGapCount;
    private long previousPublishedTick;
    private readonly System.Windows.Forms.Timer timer = new() { Interval = 125 };
    private readonly System.Windows.Forms.Timer inputTimer = new() { Interval = 15 };
    private byte[] pixels = Array.Empty<byte>();
    private readonly byte[] toolbarPixels = new byte[ToolbarBytes];
    private readonly Bitmap toolbarBitmap = new(FrameHeight, ToolbarPixels, PixelFormat.Format32bppArgb);
    private long toolbarRevision;
    private bool toolbarDirty = true;
    private readonly string logPath = Path.Combine(AppContext.BaseDirectory, "browser-host.log");
    private readonly string urlPath = Path.Combine(AppContext.BaseDirectory, "start_url.txt");
    private bool capturing;
    private bool contentLoaded;
    private bool closing;
    private long inactiveSince;
    private bool pageExpired;
    private long sequence;
    private DateTime nextProfile;
    private readonly Dictionary<int, TimeSpan> lastCpu = new();
    private DateTime lastCpuSample;
    private string decoderName = "unreported";
    private string configuredUrl = "";
    private string addressText = "";
    private bool editingAddress;
    private bool processingInput;
    private DateTime nextUrlRead;

    public BrowserHost(int parentId)
    {
        parent = Process.GetProcessById(parentId);
        mapping = MemoryMappedFile.OpenExisting($"Local\\BrowserPhase1Frames_{parentId}", MemoryMappedFileRights.ReadWrite);
        frame = mapping.CreateViewAccessor(0, HeaderBytes + FrameBytes + ToolbarBytes, MemoryMappedFileAccess.ReadWrite);
        frameMutex = Mutex.OpenExisting($"Local\\BrowserPhase1FrameMutex_{parentId}");
        if (frame.ReadUInt32(0) != 0x42525756 || frame.ReadInt32(8) != FrameWidth || frame.ReadInt32(12) != FrameHeight)
            throw new InvalidDataException("Shared frame header mismatch.");
        FormBorderStyle = FormBorderStyle.None;
        ShowInTaskbar = false;
        StartPosition = FormStartPosition.Manual;
        Location = new Point(-25000, -25000);
        ClientSize = new Size(VisualWidth, VisualHeight);
        Controls.Add(web);
        Controls.Add(toolbar);
        toolbar.Paint += (_, e) => { e.Graphics.ScaleTransform(0.5f, 0.5f); DrawToolbar(e.Graphics); };
        Shown += InitializeBrowser;
        timer.Tick += CaptureTick;
        inputTimer.Tick += InputTick;
    }

    protected override bool ShowWithoutActivation => true;
    protected override CreateParams CreateParams
    {
        get { var parameters = base.CreateParams; parameters.ExStyle |= 0x08000000 | 0x00000080; return parameters; }
    }

    private void Log(string message)
    {
        try { File.AppendAllText(logPath, $"{DateTime.Now:O} {message}\n"); } catch (IOException) { }
    }

    private async void InitializeBrowser(object? sender, EventArgs args)
    {
        frame.Write(StatusOffset, 1);
        timer.Start();
        inputTimer.Start();
        try
        {
            var profilePath = Path.Combine(AppContext.BaseDirectory, "WebView2Profile");
            var environment = await CoreWebView2Environment.CreateAsync(null, profilePath);
            if (closing) return;
            await web.EnsureCoreWebView2Async(environment);
            if (closing) return;
            web.ZoomFactor = 0.80;
            web.CoreWebView2.IsMuted = frame.ReadInt32(EnabledOffset) != 1;
            web.CoreWebView2.Settings.AreDefaultContextMenusEnabled = false;
            web.CoreWebView2.Settings.AreDevToolsEnabled = false;
            web.CoreWebView2.NavigationStarting += (_, _) => contentLoaded = false;
            web.CoreWebView2.ContentLoading += (_, _) => contentLoaded = true;
            web.CoreWebView2.NavigationCompleted += (_, e) => {
                contentLoaded = true;
                if (!editingAddress) addressText = web.CoreWebView2.Source;
                toolbarDirty = true;
                Log($"Navigation completed success={e.IsSuccess}, status={e.WebErrorStatus}");
            };
            web.CoreWebView2.SourceChanged += (_, _) => { if (!editingAddress) addressText = web.CoreWebView2.Source; toolbarDirty = true; toolbar.Invalidate(); };
            web.CoreWebView2.NewWindowRequested += (_, e) => e.Handled = true;
            web.CoreWebView2.ContainsFullScreenElementChanged += (_, _) => UpdateFullscreenLayout();
            if (profile) {
                web.CoreWebView2.GetDevToolsProtocolEventReceiver("Media.playerPropertiesChanged").DevToolsProtocolEventReceived += (_, e) => {
                    try {
                        using var json = JsonDocument.Parse(e.ParameterObjectAsJson);
                        if (json.RootElement.TryGetProperty("properties", out var props)) foreach(var property in props.EnumerateArray()) {
                            if (property.GetProperty("name").GetString() == "kVideoDecoderName") decoderName = property.GetProperty("value").GetString() ?? "unknown";
                        }
                    } catch (JsonException) { }
                };
                await web.CoreWebView2.CallDevToolsProtocolMethodAsync("Media.enable", "{}");
            }
            LoadUrl();
            try {
                bool gpuAvailable = frame.ReadUInt32(SharedGpuSink.MetadataOffset) == SharedGpuSink.Magic;
                wgc = new WindowFrameCapture(Handle, OnWgcFrame, gpuAvailable ? frame.ReadInt64(3208) : null);
                if (gpuAvailable) {
                    try { gpuSink = new SharedGpuSink(parent.Id, frame, wgc); frame.Write(SharedGpuSink.ModeOffset, 1); }
                    catch(Exception error) { frame.Write(SharedGpuSink.ModeOffset, -1); Log($"GPU sharing unavailable; using low-cost staging fallback: {error.Message}"); }
                } else frame.Write(SharedGpuSink.ModeOffset, -1);
                PublishToolbar();
                wgc.Start();
                captureRunning = true;
                Log(gpuSink is not null ? "WGC hardware capture + shared GPU fence started." : "WGC capture + staging fallback started.");
            } catch(Exception error) {
                useWgc = false; frame.Write(SharedGpuSink.ModeOffset, -1); Log($"WGC initialization failed; using CapturePreview fallback: {error.Message}");
            }
            frame.Write(StatusOffset, 2);
            Log($"WebView2 initialized; runtime {environment.BrowserVersionString}; capture viewport {web.Width}x{web.Height}");
        }
        catch (Exception error)
        {
            if (!closing) { frame.Write(StatusOffset, 3); Log($"WebView2 initialization failed: {error}"); }
        }
    }

    private void LoadUrl()
    {
        string url = File.Exists(urlPath) ? File.ReadAllText(urlPath).Trim() : "https://www.google.com/";
        if (url == configuredUrl) return;
        configuredUrl = url;
        Navigate(url);
    }

    private void Navigate(string text)
    {
        string address = text.Trim();
        if (address.Length == 0) return;
        if (!Uri.TryCreate(address, UriKind.Absolute, out Uri? uri) ||
            (uri.Scheme != Uri.UriSchemeHttps && uri.Scheme != Uri.UriSchemeHttp))
        {
            if (address.Contains('.') && !address.Contains(' ') && Uri.TryCreate("https://" + address, UriKind.Absolute, out uri))
                address = uri.AbsoluteUri;
            else address = "https://www.google.com/search?q=" + Uri.EscapeDataString(address);
        }
        editingAddress = false;
        addressText = address;
        web.CoreWebView2.Navigate(address);
        Log("Navigation requested.");
    }

    private async void InputTick(object? sender, EventArgs args)
    {
        if (closing || processingInput || web.CoreWebView2 is null || frame.ReadInt32(EnabledOffset) != 1) return;
        processingInput = true;
        try
        {
            for (int count = 0; count < 32 && !closing; ++count)
            {
                int read = frame.ReadInt32(InputReadOffset);
                int write = frame.ReadInt32(InputWriteOffset);
                if (read == write || read < 0 || read >= InputCapacity || write < 0 || write >= InputCapacity) break;
                Thread.MemoryBarrier();
                int offset = 64 + read * InputEventSize;
                int type = frame.ReadInt32(offset), x = frame.ReadInt32(offset + 4), y = frame.ReadInt32(offset + 8);
                int detail = frame.ReadInt32(offset + 12), modifiers = frame.ReadInt32(offset + 16), buttons = frame.ReadInt32(offset + 20);
                Thread.MemoryBarrier();
                int next = (read + 1) % InputCapacity;
                // Consecutive pointer motion may arrive faster than the browser
                // processes it. Keep the latest position, preserving all clicks,
                // scrolls, key events and modifier/button transitions.
                if (type % 16 == 1) {
                    while (next != write && frame.ReadInt32(64 + next * InputEventSize) == type &&
                        frame.ReadInt32(64 + next * InputEventSize + 16) == modifiers && frame.ReadInt32(64 + next * InputEventSize + 20) == buttons) {
                        x = frame.ReadInt32(64 + next * InputEventSize + 4); y = frame.ReadInt32(64 + next * InputEventSize + 8);
                        next = (next + 1) % InputCapacity;
                    }
                }
                frame.Write(InputReadOffset, next);
                bool wasEditing = editingAddress; string previousAddress = addressText;
                long inputStart=Stopwatch.GetTimestamp();
                await DispatchInput(type, x, y, detail, modifiers, buttons);
                if (wasEditing != editingAddress || previousAddress != addressText) { toolbarDirty = true; toolbar.Invalidate(); }
                if(profile){inputDispatchMs+=(Stopwatch.GetTimestamp()-inputStart)*1000.0/Stopwatch.Frequency;inputDispatchCount++;}
            }
            if (toolbarDirty) PublishToolbar();
            if (useWgc && gpuSink?.TryRefresh(orientation, pageFullscreen) == true) frame.Write(SequenceOffset,Interlocked.Increment(ref sequence));
        }
        catch (Exception error) { if (!closing) Log($"Browser input error: {error.GetType().Name}"); }
        finally { processingInput = false; }
    }

    private Task Cdp(string method, object parameters) => web.CoreWebView2.CallDevToolsProtocolMethodAsync(method, JsonSerializer.Serialize(parameters));

    private static string KeyName(int vk) => vk switch
    {
        8 => "Backspace", 9 => "Tab", 13 => "Enter", 27 => "Escape", 32 => " ", 33 => "PageUp", 34 => "PageDown",
        35 => "End", 36 => "Home", 37 => "ArrowLeft", 38 => "ArrowUp", 39 => "ArrowRight", 40 => "ArrowDown", 46 => "Delete",
        16 => "Shift", 17 => "Control", 18 => "Alt", >= 65 and <= 90 => ((char)(vk + 32)).ToString(), _ => "Unidentified"
    };

    private async Task DispatchInput(int type, int x, int y, int detail, int modifiers, int buttons)
    {
        int eventOrientation = (type / 16) & 3;
        bool eventFullscreen = (type & 64) != 0;
        type %= 16;
        if (type <= 4)
        {
            // Input is stamped with the presented frame's layout. Don't act on
            // old clickable coordinates across a layout transition. A release
            // is still forwarded to avoid leaving a browser button held down.
            bool staleLayout=eventOrientation != orientation || eventFullscreen != pageFullscreen;
            if (staleLayout && type != 3) return;
            int toolbarHeight = VisibleToolbarHeight;
            if (!staleLayout && toolbarHeight > 0 && y < toolbarHeight && y >= 0)
            {
                if (type != 2 || detail != 1) return;
                if (x < 35) { if (web.CoreWebView2.CanGoBack) web.CoreWebView2.GoBack(); }
                else if (x < 70) { if (web.CoreWebView2.CanGoForward) web.CoreWebView2.GoForward(); }
                else if (x < 105) web.CoreWebView2.Reload();
                else { editingAddress = true; addressText = ""; }
                return;
            }
            if (type == 2) editingAddress = false;
            // Clamp releases outside the projection so a drag cannot leave a mouse button held.
            // The projected frame and toolbar use physical viewport pixels;
            // DevTools mouse input uses CSS pixels, which change with page zoom.
            double zoom = Math.Max(0.1, web.ZoomFactor);
            double px = Math.Clamp(x, 0, ViewportWidth - 1) / zoom;
            double py = Math.Clamp(y - toolbarHeight, 0, ViewportHeight - toolbarHeight - 1) / zoom;
            string button = detail switch { 1 => "left", 2 => "right", 4 => "middle", _ => "none" };
            if (type == 2) {
                // Activate WebView2's document for a genuine browser click.
                // This lets Chromium accept the website's fullscreen request
                // while the offscreen host retains its no-activation window.
                nint foreground = profile ? GetForegroundWindow() : 0;
                try { await Cdp("Page.bringToFront", new { }); }
                catch (Exception error) { if (profile) Log($"Browser document activation unavailable: {error.GetType().Name}"); }
                if (profile) Log($"Browser document activation, foreground changed={foreground != GetForegroundWindow()}.");
            }
            if (type == 4) await Cdp("Input.dispatchMouseEvent", new { type = "mouseWheel", x = px, y = py, deltaX = 0, deltaY = detail, modifiers, buttons });
            else await Cdp("Input.dispatchMouseEvent", new { type = type == 1 ? "mouseMoved" : type == 2 ? "mousePressed" : "mouseReleased", x = px, y = py, button = type == 1 ? "none" : button, buttons, modifiers, clickCount = type == 1 ? 0 : 1 });
            return;
        }
        if (type == 5 && (modifiers & 2) != 0 && (detail == 187 || detail == 107 || detail == 189 || detail == 109 || detail == 48)) {
            web.ZoomFactor = detail == 48 ? 0.80 : Math.Clamp(web.ZoomFactor + (detail == 187 || detail == 107 ? 0.1 : -0.1), 0.5, 1.5);
            return;
        }
        if (type == 5 && pageFullscreen && (detail == 27 || ((modifiers & 2) != 0 && detail == 76))) {
            await web.CoreWebView2.ExecuteScriptAsync("if (document.fullscreenElement) document.exitFullscreen().catch(() => {});");
            if (detail == 27) return;
        }
        if (type == 5 && (modifiers & 2) != 0 && detail == 76) { editingAddress = true; addressText = ""; return; }
        if (editingAddress)
        {
            if (type == 5 && detail == 13) Navigate(addressText);
            else if (type == 5 && detail == 27) { editingAddress = false; addressText = web.CoreWebView2.Source; }
            else if (type == 5 && detail == 8 && addressText.Length > 0) addressText = addressText[..^1];
            else if (type == 5 && (modifiers & 2) != 0 && detail == 65) addressText = "";
            else if (type == 5 && (modifiers & 2) != 0 && detail == 86 && Clipboard.ContainsText())
            {
                string pasted = addressText + Clipboard.GetText();
                addressText = pasted[..Math.Min(2048, pasted.Length)];
            }
            else if (type == 7 && detail >= 32 && addressText.Length < 2048) addressText += (char)detail;
            return;
        }
        if (type == 7)
        {
            if (detail >= 32 && (modifiers & 2) == 0) await Cdp("Input.insertText", new { text = ((char)detail).ToString() });
            return;
        }
        if (type == 5 || type == 6)
            await Cdp("Input.dispatchKeyEvent", new { type = type == 5 ? "rawKeyDown" : "keyUp", key = KeyName(detail), windowsVirtualKeyCode = detail, nativeVirtualKeyCode = detail, modifiers });
    }

    private void DrawToolbar(Graphics graphics)
    {
        using var background = new SolidBrush(Color.FromArgb(28, 32, 38));
        using var field = new SolidBrush(editingAddress ? Color.FromArgb(247, 249, 252) : Color.FromArgb(220, 227, 235));
        using var text = new SolidBrush(Color.FromArgb(20, 26, 35));
        using var icons = new SolidBrush(Color.White);
        using var font = new Font("Segoe UI", 21, FontStyle.Regular, GraphicsUnit.Pixel);
        using var iconFont = new Font("Segoe UI Symbol", 30, FontStyle.Regular, GraphicsUnit.Pixel);
        graphics.FillRectangle(background, 0, 0, ContentWidth, ToolbarHeight * 2);
        graphics.DrawString("‹", iconFont, icons, 24, 23);
        graphics.DrawString("›", iconFont, icons, 94, 23);
        graphics.DrawString("↻", iconFont, icons, 154, 24);
        graphics.FillRectangle(field, 212, 12, ContentWidth - 224, ToolbarHeight * 2 - 24);
        string display = editingAddress ? addressText + "|" : addressText;
        if (display.Length > 60) display = editingAddress ? display[^60..] : display[..57] + "...";
        graphics.DrawString(display, font, text, new RectangleF(224, 30, ContentWidth - 245, 52));
    }

    private unsafe void PublishToolbar()
    {
        if (!toolbarDirty || closing || pageFullscreen) return;
        using (Graphics graphics = Graphics.FromImage(toolbarBitmap)) DrawToolbar(graphics);
        int labelOrientation = orientation;
        int logicalWidth = ContentWidth;
        BitmapData locked = toolbarBitmap.LockBits(new Rectangle(0,0,logicalWidth,ToolbarPixels), ImageLockMode.ReadOnly, PixelFormat.Format32bppArgb);
        try {
            fixed(byte* output=toolbarPixels) {
                if (labelOrientation == 0) {
                    for (int y=0; y<ToolbarPixels; y++) {
                        uint* source=(uint*)((byte*)locked.Scan0+(ToolbarPixels-1-y)*locked.Stride);
                        uint* dest=(uint*)(output+y*FrameWidth*4);
                        for (int x=0; x<FrameWidth; x++) dest[x] = Rgba(source[x]);
                    }
                } else {
                    for (int y=0; y<FrameHeight; y++) {
                        uint* dest=(uint*)(output+y*LandscapeToolbarPitch);
                        int sx = labelOrientation == 1 ? y : FrameHeight-1-y;
                        for (int x=0; x<ToolbarPixels; x++) {
                            int sy = labelOrientation == 1 ? x : ToolbarPixels-1-x;
                            dest[x] = Rgba(((uint*)((byte*)locked.Scan0+sy*locked.Stride))[sx]);
                        }
                    }
                }
            }
        } finally { toolbarBitmap.UnlockBits(locked); }
        if(!frameMutex.WaitOne(0)) return;
        try {
            frame.WriteArray(HeaderBytes+FrameBytes,toolbarPixels,0,toolbarPixels.Length);
            frame.Write(3248,labelOrientation);
            frame.Write(ToolbarRevisionOffset,++toolbarRevision);
        } finally {frameMutex.ReleaseMutex();}
        toolbarDirty=false;
        gpuSink?.RequestRefresh();
    }

    private void UpdateAudioLifecycle(bool active)
    {
        var core = web.CoreWebView2;
        if (core is null) return;
        bool background = frame.ReadInt32(BackgroundAudioOffset) == 1;
        bool audible = active || background;
        if (core.IsMuted == audible) {
            core.IsMuted = !audible;
            Log(audible ? "Audio resumed." : "Audio muted while Browser is closed.");
        }
        if (audible) {
            inactiveSince = 0;
            if (active && pageExpired) {
                pageExpired = false;
                configuredUrl = "";
                editingAddress = false;
                LoadUrl();
                Log("Opened a fresh browser page after expiry.");
            }
        } else if (!pageExpired) {
            if (inactiveSince == 0) inactiveSince = Environment.TickCount64;
            if (Environment.TickCount64 - inactiveSince >= 30000) {
                pageExpired = true;
                core.Stop();
                core.Navigate("about:blank");
                Log("Closed inactive browser page after 30 seconds.");
            }
        }
    }

    private void UpdateOrientation()
    {
        int requested = frame.ReadInt32(DesiredOrientationOffset);
        if (requested < 0 || requested > 2 || requested == orientation) return;
        if (wgc is not null && captureRunning) { wgc.Stop(); captureRunning = false; }
        staging?.Dispose(); staging = null;
        orientation = requested;
        ClientSize = new Size(ViewportWidth, ViewportHeight);
        toolbarDirty = true;
        toolbar.Invalidate();
        PublishToolbar();
        Log($"Orientation changed to {orientation}; viewport {ViewportWidth}x{ViewportHeight}.");
    }

    private void UpdateFullscreenLayout()
    {
        if (closing || web.CoreWebView2 is not { } core) return;
        bool fullscreen = core.ContainsFullScreenElement;
        if (fullscreen == pageFullscreen) return;
        // Stop the old capture session before changing layout so a frame
        // captured with a toolbar cannot be labeled as a fullscreen frame.
        // The host form retains its existing portrait/landscape dimensions.
        if (wgc is not null && captureRunning) { wgc.Stop(); captureRunning = false; }
        pageFullscreen = fullscreen;
        if (fullscreen) editingAddress = false;
        toolbar.Visible = !fullscreen;
        PerformLayout();
        toolbarDirty = true;
        if (!fullscreen) {
            toolbar.Invalidate();
            PublishToolbar();
        }
        Log($"Website fullscreen {(fullscreen ? "entered" : "exited")}; viewport {ViewportWidth}x{ViewportHeight}; web content {web.Width}x{web.Height}.");
    }

    private static uint Rgba(uint bgra) => 0xFF000000u | ((bgra & 0xFFu) << 16) | (bgra & 0xFF00u) | ((bgra >> 16) & 0xFFu);

    private void CompositeToolbar(byte[] destination, int mode)
    {
        if (mode == 0) Buffer.BlockCopy(toolbarPixels,0,destination,FrameBytes-FrameWidth*ToolbarPixels*4,FrameWidth*ToolbarPixels*4);
        else {
            int offset = mode == 2 ? (FrameWidth-ToolbarPixels)*4 : 0;
            for (int y=0; y<FrameHeight; y++) Buffer.BlockCopy(toolbarPixels,y*LandscapeToolbarPitch,destination,y*FrameWidth*4+offset,ToolbarPixels*4);
        }
    }

    private void UpdateCaptureLifecycle(bool active)
    {
        if (closing || web.CoreWebView2 is not { } core) return;
        bool background = frame.ReadInt32(BackgroundAudioOffset) == 1;
        bool showWeb = active || background;
        if (inputTimer.Enabled != active) {
            if (active) inputTimer.Start(); else inputTimer.Stop();
        }
        if (web.Visible != showWeb) {
            if (showWeb && core.IsSuspended) core.Resume();
            web.Visible = showWeb;
        }
        if (wgc is not null && captureRunning != active && useWgc) {
            try {
                if (active) { nextGpuCapture = 0; wgc.Start(); }
                else wgc.Stop();
                captureRunning = active;
                Log(active ? "GPU capture resumed." : "GPU capture stopped while Browser is closed.");
            } catch (Exception error) {
                // A failed capture-session restart must leave the supported preview path usable.
                useWgc = false; captureRunning = false; frame.Write(SharedGpuSink.ModeOffset, -1);
                Log($"Capture session change failed; using CapturePreview fallback: {error.Message}");
            }
        }
        if (!pageExpired) suspendAttempted = false;
        if (!showWeb && pageExpired && contentLoaded && !core.IsSuspended && !suspendPending && !suspendAttempted) {
            suspendAttempted = true;
            SuspendExpiredPage(core);
        }
    }

    private async void SuspendExpiredPage(CoreWebView2 core)
    {
        suspendPending = true;
        try {
            bool suspended = await core.TrySuspendAsync();
            if (!closing && suspended && (frame.ReadInt32(EnabledOffset) == 1 || frame.ReadInt32(BackgroundAudioOffset) == 1)) core.Resume();
        } catch (Exception error) { if (!closing) Log($"Idle renderer suspension unavailable: {error.GetType().Name}"); }
        finally { suspendPending = false; }
    }

    private async void CaptureTick(object? sender, EventArgs args)
    {
        if (parent.HasExited || frame.ReadInt32(EnabledOffset) < 0) { Close(); return; }
        bool active = frame.ReadInt32(EnabledOffset) == 1;
        UpdateAudioLifecycle(active);
        if (!capturing) UpdateOrientation();
        UpdateCaptureLifecycle(active);
        if (capturing || web.CoreWebView2 is null || !active) return;
        if (useWgc) {
            if(DateTime.UtcNow>=nextUrlRead){nextUrlRead=DateTime.UtcNow.AddSeconds(1);LoadUrl();}
            if(profile && DateTime.UtcNow>=nextProfile) {
                nextProfile=DateTime.UtcNow.AddSeconds(5); capturing=true;
                try { await ProfileSnapshot(); } catch(Exception e){if(!closing)Log($"Profile snapshot failed: {e.GetType().Name}");} finally {capturing=false;}
            }
            return;
        }
        capturing = true;
        try
        {
            if (DateTime.UtcNow >= nextUrlRead)
            {
                nextUrlRead = DateTime.UtcNow.AddSeconds(1);
                LoadUrl();
            }
            if (!contentLoaded) return;
            if (pixels.Length != FrameBytes) pixels = new byte[FrameBytes];
            int currentOrientation = orientation;
            bool currentFullscreen = pageFullscreen;
            using var preview = new MemoryStream();
            await web.CoreWebView2.CapturePreviewAsync(CoreWebView2CapturePreviewImageFormat.Png, preview);
            if (closing || frame.ReadInt32(EnabledOffset) != 1 || currentOrientation != orientation || currentFullscreen != pageFullscreen) return;
            preview.Position = 0;
            using var original = new Bitmap(preview);
            using var scaled = new Bitmap(ContentWidth, ViewportHeight*2, PixelFormat.Format32bppArgb);
            using (Graphics graphics = Graphics.FromImage(scaled))
            {
                int toolbarHeight = currentFullscreen ? 0 : ToolbarHeight * 2;
                graphics.DrawImage(original, new Rectangle(0, toolbarHeight, ContentWidth, ViewportHeight*2 - toolbarHeight));
                if (!currentFullscreen) DrawToolbar(graphics);
            }
            ConvertToPhonePixels(scaled, currentOrientation);
            if (!frameMutex.WaitOne(0)) return;
            try
            {
                frame.WriteArray(HeaderBytes, pixels, 0, pixels.Length);
                frame.Write(FrameOrientationOffset, currentOrientation);
                frame.Write(FrameFullscreenOffset, currentFullscreen ? 1 : 0);
                frame.Write(SequenceOffset, ++sequence);
            }
            finally { frameMutex.ReleaseMutex(); }
            if (sequence == 1 || sequence % 30 == 0) Log($"Published browser frame {sequence} ({original.Width}x{original.Height})");
        }
        catch (Exception error) { if (!closing) Log($"Capture failed: {error.Message}"); }
        finally { capturing = false; }
    }

    private async Task ProfileSnapshot()
    {
        var now = DateTime.UtcNow;
        double elapsed = (now - lastCpuSample).TotalSeconds;
        double cpuMs = 0;
        long workingSet = 0;
        var ids = web.CoreWebView2.Environment.GetProcessInfos().Select(info => info.ProcessId).Append(Environment.ProcessId).Distinct();
        foreach(int id in ids) {
            try {
                using var process=Process.GetProcessById(id);
                TimeSpan total=process.TotalProcessorTime;
                if(lastCpu.TryGetValue(id,out var old)) cpuMs+=(total-old).TotalMilliseconds;
                lastCpu[id]=total; workingSet+=process.WorkingSet64;
            } catch(ArgumentException) { } catch(System.ComponentModel.Win32Exception) { }
        }
        lastCpuSample=now;
        string quality=await web.CoreWebView2.ExecuteScriptAsync("JSON.stringify(Array.from(document.querySelectorAll('video')).map(v=>({time:v.currentTime,w:v.videoWidth,h:v.videoHeight,ready:v.readyState,total:v.getVideoPlaybackQuality().totalVideoFrames,dropped:v.getVideoPlaybackQuality().droppedVideoFrames})))");
        Log($"PROFILE browser+host CPU={cpuMs/Math.Max(0.001,elapsed*10):F1}% of one core, workingSetMiB={workingSet/(1024*1024)}, decoder={decoderName}, frames={sequence}, video={quality}");
    }

    private unsafe void OnWgcFrame(ID3D11Texture2D source, int width, int height)
    {
        if(!wgcSizeLogged){wgcSizeLogged=true;Log($"WGC first frame: {width}x{height}, texture {source.Description.Width}x{source.Description.Height}");}
        if (closing || !useWgc || frame.ReadInt32(EnabledOffset) != 1 || width != ViewportWidth || height != ViewportHeight || wgc is null) return;
        long now = Stopwatch.GetTimestamp();
        if (gpuSink is null && (now - lastWgcTimestamp) * 1000.0 / Stopwatch.Frequency < 25) return;
        // Preserve 30 FPS video cadence with headroom for display/capture jitter.
        // Excess frames from high-refresh compositors are never copied or converted.
        if (gpuSink is not null && now < nextGpuCapture - Stopwatch.Frequency / 500) return;
        lastWgcTimestamp = now;
        try {
            if (gpuSink is not null) {
                if(gpuSink.Submit(source, orientation, pageFullscreen)) {
                    long period = Stopwatch.Frequency / 40;
                    nextGpuCapture = Math.Max(now + period / 2, Math.Max(nextGpuCapture + period, now));
                    frame.Write(SequenceOffset,Interlocked.Increment(ref sequence));
                    if(profile) {
                        long submitted=Stopwatch.GetTimestamp();
                        if(previousPublishedTick!=0)captureGaps[captureGapCount++]=(submitted-previousPublishedTick)*1000.0/Stopwatch.Frequency;
                        previousPublishedTick=submitted;
                        if(captureGapCount==captureGaps.Length) {
                            Array.Sort(captureGaps);
                            Log($"GPU capture frames={sequence}, busyDrops={gpuSink.BusyDrops}, submitMeanMs={gpuSink.SubmitMs/gpuSink.Submitted:F2}, gapP50={captureGaps[60]:F1}ms, gapP95={captureGaps[114]:F1}ms, gapMax={captureGaps[119]:F1}ms, inputMeanMs={inputDispatchMs/Math.Max(1,inputDispatchCount):F2}");
                            captureGapCount=0;
                        }
                    } else if(sequence==1)Log("First live GPU capture submitted.");
                }
                return;
            }
            var start = Stopwatch.GetTimestamp();
            if (pixels.Length != FrameBytes) pixels = new byte[FrameBytes];
            if (staging is null) {
                var desc = source.Description; desc.Usage = ResourceUsage.Staging; desc.BindFlags = BindFlags.None;
                desc.CPUAccessFlags = CpuAccessFlags.Read; desc.MiscFlags = ResourceOptionFlags.None;
                staging = wgc.Device.CreateTexture2D(desc);
            }
            wgc.Context.CopyResource(staging, source);
            var mapped = wgc.Context.Map(staging, 0, MapMode.Read, Vortice.Direct3D11.MapFlags.None);
            try {
                fixed(byte* output = pixels) {
                    int mode = orientation;
                    for(int y=0;y<FrameHeight;y++) {
                        uint* dest=(uint*)(output+y*FrameWidth*4);
                        for(int x=0;x<FrameWidth;x++) {
                            int sx = mode == 0 ? x/2 : mode == 1 ? y/2 : (FrameHeight-1-y)/2;
                            int sy = mode == 0 ? (FrameHeight-1-y)/2 : mode == 1 ? x/2 : (FrameWidth-1-x)/2;
                            dest[x]=Rgba(((uint*)((byte*)mapped.DataPointer+sy*mapped.RowPitch))[sx]);
                        }
                    }
                }
            } finally { wgc.Context.Unmap(staging,0); }
            wgcReadbackMs+=(Stopwatch.GetTimestamp()-start)*1000.0/Stopwatch.Frequency;
            if (!frameMutex.WaitOne(0)) return;
            try { if (!pageFullscreen) CompositeToolbar(pixels, orientation); frame.WriteArray(HeaderBytes,pixels,0,pixels.Length); frame.Write(FrameOrientationOffset,orientation); frame.Write(FrameFullscreenOffset,pageFullscreen ? 1 : 0); frame.Write(SequenceOffset,Interlocked.Increment(ref sequence)); }
            finally {frameMutex.ReleaseMutex();}
            if(++wgcCount%120==0 && profile) Log($"WGC capture={wgcCount} readback+convert={wgcReadbackMs/120:F2}ms");
            if(wgcCount%120==0)wgcReadbackMs=0;
        } catch(Exception error){if(!closing)Log($"WGC capture error: {error.Message}");}
    }

    private unsafe void ConvertToPhonePixels(Bitmap bitmap, int mode)
    {
        BitmapData locked = bitmap.LockBits(new Rectangle(0,0,bitmap.Width,bitmap.Height), ImageLockMode.ReadOnly, PixelFormat.Format32bppArgb);
        try {
            fixed(byte* destination=pixels) {
                for(int y=0;y<FrameHeight;y++) {
                    uint* row=(uint*)(destination+y*FrameWidth*4);
                    for(int x=0;x<FrameWidth;x++) {
                        int sx=mode==0 ? x : mode==1 ? y : FrameHeight-1-y;
                        int sy=mode==0 ? FrameHeight-1-y : mode==1 ? x : FrameWidth-1-x;
                        row[x]=Rgba(((uint*)((byte*)locked.Scan0+sy*locked.Stride))[sx]);
                    }
                }
            }
        } finally { bitmap.UnlockBits(locked); }
    }

    protected override void OnFormClosing(FormClosingEventArgs e)
    {
        closing = true;
        timer.Stop();
        inputTimer.Stop();
        wgc?.Dispose(); gpuSink?.Dispose(); staging?.Dispose(); toolbarBitmap.Dispose();
        if (web.CoreWebView2 is not null) web.CoreWebView2.IsMuted = true;
        web.Dispose();
        frame.Write(StatusOffset, 0);
        frameMutex.Dispose();
        frame.Dispose();
        mapping.Dispose();
        parent.Dispose();
        base.OnFormClosing(e);
    }
}


