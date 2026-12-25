using System.Diagnostics;
using System.IO.MemoryMappedFiles;
using System.Runtime.InteropServices;
using Vortice.Direct3D11;

// Same-adapter shared D3D12 texture/fence. Odd values belong to the browser;
// even values mean the consumer finished reading the texture. Never wait on
// the capture callback, and never overwrite an in-flight shared frame.
internal sealed class SharedGpuSink : IDisposable
{
    public const int MetadataOffset = 3200, ModeOffset = 3232;
    public const uint Magic = 0x47505531;
    private readonly ID3D11Texture2D texture;
    private readonly MemoryMappedViewAccessor mapping;
    private int lastOrientation;
    private bool lastFullscreen;
    private readonly ID3D11Fence fence;
    private readonly ID3D11DeviceContext4 context;
    private ulong readyValue = 1;
    private readonly object sync = new();
    private bool hasFrame;
    private bool needsRefresh;
    public long Submitted { get; private set; }
    public long BusyDrops { get; private set; }
    public double SubmitMs { get; private set; }

    [DllImport("kernel32.dll", SetLastError = true)] private static extern nint OpenProcess(uint access, bool inherit, int pid);
    [DllImport("kernel32.dll")] private static extern nint GetCurrentProcess();
    [DllImport("kernel32.dll", SetLastError = true)] private static extern bool DuplicateHandle(nint sourceProcess, nint sourceHandle, nint targetProcess, out nint target, uint access, bool inherit, uint options);
    [DllImport("kernel32.dll")] private static extern bool CloseHandle(nint handle);

    public SharedGpuSink(int parentId, MemoryMappedViewAccessor mapping, WindowFrameCapture capture)
    {
        this.mapping = mapping;
        nint source = OpenProcess(0x40, false, parentId);
        if (source == 0) throw new System.ComponentModel.Win32Exception();
        nint textureHandle = 0, fenceHandle = 0;
        try {
            if (!DuplicateHandle(source, (nint)mapping.ReadInt64(3216), GetCurrentProcess(), out textureHandle, 0, false, 2) ||
                !DuplicateHandle(source, (nint)mapping.ReadInt64(3224), GetCurrentProcess(), out fenceHandle, 0, false, 2)) throw new System.ComponentModel.Win32Exception();
            using var device1 = capture.Device.QueryInterface<ID3D11Device1>();
            using var device5 = capture.Device.QueryInterface<ID3D11Device5>();
            try { texture = device1.OpenSharedResource1<ID3D11Texture2D>(textureHandle); }
            catch (Exception e) { throw new InvalidOperationException("OpenSharedResource1: " + e.Message, e); }
            try { fence = device5.OpenSharedFence(fenceHandle); }
            catch (Exception e) { throw new InvalidOperationException("OpenSharedFence: " + e.Message, e); }
            context = capture.Context.QueryInterface<ID3D11DeviceContext4>();
        } finally { if(textureHandle!=0) CloseHandle(textureHandle); if(fenceHandle!=0) CloseHandle(fenceHandle); CloseHandle(source); }
    }

    public bool Submit(ID3D11Texture2D source, int orientation, bool fullscreen)
    {
        lock (sync) {
            if (fence.CompletedValue < readyValue - 1) { BusyDrops++; return false; }
            long start = Stopwatch.GetTimestamp();
            context.CopySubresourceRegion(texture, 0, 0, 0, 0, source, 0, null);
            lastOrientation = orientation;
            lastFullscreen = fullscreen;
            PublishFence();
            hasFrame = true;
            SubmitMs += (Stopwatch.GetTimestamp()-start)*1000.0/Stopwatch.Frequency;
            return true;
        }
    }

    public void RequestRefresh() { lock (sync) needsRefresh = true; }

    // A toolbar text edit can change the shared image even when the website is
    // static. Hand the existing capture surface back without another GPU copy.
    public bool TryRefresh(int orientation, bool fullscreen)
    {
        lock (sync) {
            if (!needsRefresh || !hasFrame || lastOrientation != orientation || lastFullscreen != fullscreen ||
                fence.CompletedValue < readyValue - 1) return false;
            PublishFence();
            return true;
        }
    }

    private void PublishFence()
    {
        mapping.Write(44, lastOrientation);
        mapping.Write(48, lastFullscreen ? 1 : 0);
        Thread.MemoryBarrier();
        context.Signal(fence, readyValue);
        context.Flush();
        readyValue += 2;
        Submitted++;
        needsRefresh = false;
    }

    public void Dispose() { context.Dispose(); fence.Dispose(); texture.Dispose(); }
}

