using System.Runtime.InteropServices;
using Windows.Graphics.Capture;
using Windows.Graphics.DirectX;
using Windows.Graphics.DirectX.Direct3D11;
using Vortice.Direct3D;
using Vortice.Direct3D11;
using Vortice.DXGI;
using WinRT;

internal sealed unsafe class WindowFrameCapture : IDisposable
{
    private readonly ID3D11Device device;
    private readonly ID3D11DeviceContext context;
    private readonly IDirect3DDevice winrtDevice;
    private readonly nint window;
    private Direct3D11CaptureFramePool? pool;
    private GraphicsCaptureSession? session;
    private readonly Action<ID3D11Texture2D, int, int> onFrame;
    private readonly object sync = new();
    private bool disposed;

    [DllImport("combase.dll")] private static extern int WindowsCreateString([MarshalAs(UnmanagedType.LPWStr)] string text, uint length, out nint value);
    [DllImport("combase.dll")] private static extern int WindowsDeleteString(nint value);
    [DllImport("combase.dll")] private static extern int RoGetActivationFactory(nint name, in Guid iid, out nint factory);
    [DllImport("d3d11.dll")] private static extern int CreateDirect3D11DeviceFromDXGIDevice(nint dxgiDevice, out nint inspectable);

    public WindowFrameCapture(nint hwnd, Action<ID3D11Texture2D, int, int> callback, long? adapterLuid = null)
    {
        if (!GraphicsCaptureSession.IsSupported()) throw new NotSupportedException("Windows Graphics Capture unavailable");
        if (adapterLuid is long luid) {
            using var factory = DXGI.CreateDXGIFactory1<IDXGIFactory4>();
            using var adapter = factory.EnumAdapterByLuid<IDXGIAdapter1>((Vortice.Luid)luid);
            D3D11.D3D11CreateDevice(adapter, DriverType.Unknown, DeviceCreationFlags.BgraSupport,
                null!, out device, out context).CheckError();
        } else D3D11.D3D11CreateDevice(null, DriverType.Hardware, DeviceCreationFlags.BgraSupport,
            null!, out device, out context).CheckError();
        using var dxgi = device.QueryInterface<IDXGIDevice>();
        Marshal.ThrowExceptionForHR(CreateDirect3D11DeviceFromDXGIDevice(dxgi.NativePointer, out nint abiDevice));
        try { winrtDevice = MarshalInterface<IDirect3DDevice>.FromAbi(abiDevice); }
        finally { Marshal.Release(abiDevice); }
        window = hwnd;
        onFrame = callback;
    }
    public ID3D11Device Device => device;
    public ID3D11DeviceContext Context => context;
    public void Start()
    {
        lock (sync) {
            if (disposed || session is not null) return;
            // A closed capture session invalidates the previous pool on some
            // Windows builds. Recreate both while retaining the D3D11 device.
            var item = CaptureItem(window);
            var nextPool = Direct3D11CaptureFramePool.CreateFreeThreaded(winrtDevice, DirectXPixelFormat.B8G8R8A8UIntNormalized, 2, item.Size);
            GraphicsCaptureSession? next = null;
            try {
                next = nextPool.CreateCaptureSession(item);
                next.IsCursorCaptureEnabled = false;
                pool = nextPool;
                session = next;
                nextPool.FrameArrived += FrameArrived;
                next.StartCapture();
            } catch {
                nextPool.FrameArrived -= FrameArrived;
                session = null; pool = null;
                next?.Dispose(); nextPool.Dispose();
                throw;
            }
        }
    }
    public void Stop()
    {
        GraphicsCaptureSession? previous;
        Direct3D11CaptureFramePool? previousPool;
        lock (sync) {
            previous = session; session = null;
            previousPool = pool; pool = null;
            if (previousPool is not null) previousPool.FrameArrived -= FrameArrived;
        }
        // Close outside the callback lock so WGC can finish pending notifications.
        previous?.Dispose(); previousPool?.Dispose();
    }
    private static GraphicsCaptureItem CaptureItem(nint hwnd)
    {
        const string type = "Windows.Graphics.Capture.GraphicsCaptureItem";
        Guid interop = new("3628e81b-3cac-4c60-b7f4-23ce0e0c3356");
        Guid itemId = new("79c3f95b-31f7-4ec2-a464-632ef5d30760");
        Marshal.ThrowExceptionForHR(WindowsCreateString(type, (uint)type.Length, out nint name));
        nint factory = 0, result = 0;
        try
        {
            Marshal.ThrowExceptionForHR(RoGetActivationFactory(name, in interop, out factory));
            var create = (delegate* unmanaged[Stdcall]<nint, nint, Guid*, nint*, int>)(*(nint**)factory)[3];
            Marshal.ThrowExceptionForHR(create(factory, hwnd, &itemId, &result));
            return MarshalInterface<GraphicsCaptureItem>.FromAbi(result);
        }
        finally { if (result != 0) Marshal.Release(result); if (factory != 0) Marshal.Release(factory); WindowsDeleteString(name); }
    }
    private static ID3D11Texture2D GetTexture(IDirect3DSurface surface)
    {
        Guid accessor = new("A9B3D012-3DF2-4EE3-B8D1-8695F457D3C1");
        Guid textureId = typeof(ID3D11Texture2D).GUID;
        nint abi = MarshalInterface<IDirect3DSurface>.FromManaged(surface), access = 0, result = 0;
        try
        {
            Marshal.ThrowExceptionForHR(Marshal.QueryInterface(abi, ref accessor, out access));
            var get = (delegate* unmanaged[Stdcall]<nint, Guid*, nint*, int>)(*(nint**)access)[3];
            Marshal.ThrowExceptionForHR(get(access, &textureId, &result));
            return new ID3D11Texture2D(result);
        }
        finally { if (access != 0) Marshal.Release(access); Marshal.Release(abi); }
    }
    private void FrameArrived(Direct3D11CaptureFramePool sender, object args)
    {
        lock (sync)
        {
            if (disposed || session is null || pool is null || !ReferenceEquals(sender, pool)) return;
            using var frame = sender.TryGetNextFrame();
            if (frame is null) return;
            using var texture = GetTexture(frame.Surface);
            onFrame(texture, frame.ContentSize.Width, frame.ContentSize.Height);
        }
    }
    public void Dispose()
    {
        lock (sync)
        {
            if (disposed) return;
            disposed = true;
        }
        Stop(); winrtDevice.Dispose(); context.Dispose(); device.Dispose();
    }
}
