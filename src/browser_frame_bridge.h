#pragma once
#include <windows.h>
#include <d3d12.h>
#include <atomic>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>

// In-memory WebView2 frame transport and independently fenced GPU producer.
// The game thread adopts complete immutable textures. Pooled GPU textures are
// recycled only after the REDGraph engine-frame retirement fence has passed.
class BrowserFrameBridge {
public:
    static constexpr UINT Width = 1024, Height = 1976;
    static constexpr size_t HeaderBytes = 4096, Bytes = size_t(Width) * Height * 4;
    static constexpr UINT ToolbarHeight = 100;
    static constexpr UINT LandscapeToolbarPitch = 512;
    static constexpr size_t ToolbarBytes = size_t(LandscapeToolbarPitch) * Height;
    static constexpr uint32_t Magic = 0x42525756;

    bool start(ID3D12Device* graphicsDevice, const rg_host* api, const wchar_t* executable, ID3D12RootSignature* conversionRoot = nullptr, ID3D12PipelineState* conversionPipeline = nullptr, const volatile unsigned char* raised = nullptr) {
        device = graphicsDevice; host = api; root = conversionRoot; pipeline = conversionPipeline; phoneRaised = raised;
        if (std::wcslen(executable) >= std::size(executablePath)) return false;
        std::wcscpy(executablePath, executable);
        thread = CreateThread(nullptr, 0, threadEntry, this, 0, nullptr);
        return thread != nullptr;
    }
    void setActive(bool active) { requested.store(active, std::memory_order_release); }
    void setBackgroundAudio(bool enabled) { backgroundAudio.store(enabled, std::memory_order_release); }
    void setOrientation(int orientation) { desiredOrientation.store(orientation, std::memory_order_release); }
    int orientationOf(ID3D12Resource* resource, int fallback = 0) const {
        for (const auto& slot : pool) if (slot.texture == resource) return slot.orientation.load(std::memory_order_acquire);
        return fallback;
    }
    bool fullscreenOf(ID3D12Resource* resource, bool fallback = false) const {
        for (const auto& slot : pool) if (slot.texture == resource) return slot.fullscreen.load(std::memory_order_acquire);
        return fallback;
    }
    struct InputEvent { int type, x, y, detail, modifiers, buttons; };
    void sendInput(const InputEvent& event) {
        if (!TryAcquireSRWLockExclusive(&inputLock)) return;
        if (memory) {
            const LONG write = InterlockedCompareExchange(&memory->inputWrite, 0, 0);
            const LONG read = InterlockedCompareExchange(&memory->inputRead, 0, 0);
            const LONG next = (write + 1) % InputCapacity;
            if (next != read) {
                auto* events = reinterpret_cast<InputEvent*>(reinterpret_cast<unsigned char*>(memory) + 64);
                events[write] = event;
                InterlockedExchange(&memory->inputWrite, next);
            }
        }
        ReleaseSRWLockExclusive(&inputLock);
    }
    ID3D12Resource* takeFrame(int* orientation = nullptr, bool* fullscreen = nullptr) {
        if (!TryAcquireSRWLockExclusive(&pendingLock)) return nullptr;
        auto* result = pending;
        if (result && orientation) *orientation = pendingOrientation;
        if (result && fullscreen) *fullscreen = pendingFullscreen;
        pending = nullptr;
        ReleaseSRWLockExclusive(&pendingLock);
        return result;
    }
    void releaseConsumed(ID3D12Resource* resource) {
        if (!resource) return;
        for (auto& slot : pool) if (slot.texture == resource) {
            slot.state.store(Retired, std::memory_order_release);
            return;
        }
        host->retire(resource);
    }
    void stop() {
        stopping.store(true, std::memory_order_release);
        if (thread && WaitForSingleObject(thread, 5000) == WAIT_OBJECT_0) { CloseHandle(thread); thread = nullptr; }
        if (auto* frame = takeFrame()) recyclePending(frame);
    }
private:
    static constexpr LONG InputCapacity = 128;
    struct Header { uint32_t magic; volatile LONG enabled; uint32_t width, height; uint64_t sequence; volatile LONG status, inputWrite, inputRead, backgroundAudio, desiredOrientation, frameOrientation, frameFullscreen; };
    SRWLOCK inputLock = SRWLOCK_INIT;
    static_assert(offsetof(Header, sequence) == 16 && offsetof(Header, status) == 24 && offsetof(Header, frameFullscreen) == 48 && sizeof(Header) <= 64);
    ID3D12Device* device = nullptr;
    const rg_host* host = nullptr;
    std::atomic<bool> requested{false}, stopping{false}, backgroundAudio{false};
    const volatile unsigned char* phoneRaised = nullptr;
    HANDLE browserJob = nullptr;
    std::atomic<int> desiredOrientation{0};
    SRWLOCK pendingLock = SRWLOCK_INIT;
    ID3D12Resource* pending = nullptr;
    int pendingOrientation = 0, cpuOrientation = 0;
    bool pendingFullscreen = false, cpuFullscreen = false;
    void publishFrame(ID3D12Resource* resource, int orientation, bool fullscreen) {
        AcquireSRWLockExclusive(&pendingLock);
        auto* stale = pending;
        pending = resource; pendingOrientation = orientation; pendingFullscreen = fullscreen;
        ReleaseSRWLockExclusive(&pendingLock);
        if (stale) recyclePending(stale);
    }
    HANDLE thread = nullptr, mapping = nullptr, mutex = nullptr, process = nullptr, event = nullptr;
    Header* memory = nullptr;
    wchar_t executablePath[32768]{};
    ID3D12CommandQueue* queue = nullptr;
    ID3D12CommandAllocator* allocator = nullptr;
    ID3D12GraphicsCommandList* commands = nullptr;
    ID3D12Fence* fence = nullptr;
    ID3D12Resource* upload = nullptr;
    uint8_t* mapped = nullptr;
    D3D12_RESOURCE_DESC textureDesc{};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    uint64_t lastSequence = 0, fenceValue = 0;
    LONG previousStatus = -1;
    bool inFlight = false;
    static constexpr UINT CaptureWidth = 512, CaptureHeight = 988;
    static constexpr size_t GpuMetadata = 3200, GpuMode = 3232;
    static constexpr uint32_t GpuMagic = 0x47505531;
    ID3D12Resource* shared = nullptr;
    ID3D12Fence* sharedFence = nullptr;
    HANDLE sharedHandle = nullptr, sharedFenceHandle = nullptr, sharedEvent = nullptr;
    uint64_t armedSharedValue = 0;
    ID3D12RootSignature* root = nullptr;
    ID3D12PipelineState* pipeline = nullptr;
    ID3D12DescriptorHeap* views = nullptr;
    ID3D12Resource* toolbarUpload = nullptr;
    uint8_t* toolbarMapped = nullptr;
    uint64_t toolbarRevision = 0;
    int toolbarOrientation = -1;
    enum SlotState { Free, InUse, Retired, Waiting };
    struct PoolSlot { ID3D12Resource* texture = nullptr; std::atomic<int> state{Free}, orientation{0}; std::atomic<bool> fullscreen{false}; uint64_t after = 0; bool written = false; };
    std::array<PoolSlot, 8> pool{};
    uint64_t lastSharedEven = 0, submittedEven = 0, gpuFrames = 0, poolDrops = 0;
    PoolSlot* gpuInFlight = nullptr;
    ULONGLONG nextRetireCheck = 0;
    double conversionMs = 0.0, maxConversionMs = 0.0;
    LARGE_INTEGER clockFrequency{};
    LARGE_INTEGER conversionStart{};

    static DWORD WINAPI threadEntry(void* context) { static_cast<BrowserFrameBridge*>(context)->run(); return 0; }
    void log(const char* line) const { host->log(RG_LOG_INFO, line); }
    void error(const char* line) const { host->log(RG_LOG_ERROR, line); }

    bool createTransport() {
        wchar_t mapName[80]{}, mutexName[80]{};
        const DWORD pid = GetCurrentProcessId();
        std::swprintf(mapName, std::size(mapName), L"Local\\BrowserPhase1Frames_%lu", static_cast<unsigned long>(pid));
        std::swprintf(mutexName, std::size(mutexName), L"Local\\BrowserPhase1FrameMutex_%lu", static_cast<unsigned long>(pid));
        mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, static_cast<DWORD>(HeaderBytes + Bytes + ToolbarBytes), mapName);
        mutex = CreateMutexW(nullptr, FALSE, mutexName);
        if (!mapping || !mutex) return false;
        auto* view = static_cast<Header*>(MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, HeaderBytes + Bytes + ToolbarBytes));
        if (!view) return false;
        std::memset(view, 0, HeaderBytes);
        view->magic = Magic; view->width = Width; view->height = Height;
        AcquireSRWLockExclusive(&inputLock); memory = view; ReleaseSRWLockExclusive(&inputLock);
        return true;
    }

    bool launchHost() {
        wchar_t commandLine[32768]{};
        const int length = std::swprintf(commandLine, std::size(commandLine), L"\"%ls\" %lu", executablePath, static_cast<unsigned long>(GetCurrentProcessId()));
        if (length <= 0 || length >= static_cast<int>(std::size(commandLine))) return false;
        STARTUPINFOW startup{}; startup.cb = sizeof startup; startup.dwFlags = STARTF_USESHOWWINDOW; startup.wShowWindow = SW_HIDE;
        PROCESS_INFORMATION info{};
        if (!CreateProcessW(executablePath, commandLine, nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, nullptr, &startup, &info)) {
            char line[100]; std::snprintf(line, sizeof line, "BrowserWebView2: host launch failed (%lu)", GetLastError()); error(line); return false;
        }
        process = info.hProcess;
        browserJob = CreateJobObjectW(nullptr, nullptr);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!browserJob || !SetInformationJobObject(browserJob, JobObjectExtendedLimitInformation, &limits, sizeof limits) ||
            !AssignProcessToJobObject(browserJob, process)) {
            if (browserJob) CloseHandle(browserJob);
            browserJob = nullptr;
            log("BrowserWebView2: process job unavailable; host parent watchdog remains active");
        } else log("BrowserWebView2: host process tree bound to game lifetime");
        if (ResumeThread(info.hThread) == static_cast<DWORD>(-1)) {
            TerminateProcess(process, 1); CloseHandle(info.hThread); return false;
        }
        CloseHandle(info.hThread);
        log("BrowserWebView2: started one offscreen WebView2 host");
        return true;
    }

    bool createUploader() {
        D3D12_COMMAND_QUEUE_DESC q{}; q.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (FAILED(device->CreateCommandQueue(&q, __uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&queue))) ||
            FAILED(device->CreateCommandAllocator(q.Type, __uuidof(ID3D12CommandAllocator), reinterpret_cast<void**>(&allocator))) ||
            FAILED(device->CreateCommandList(0, q.Type, allocator, nullptr, __uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void**>(&commands))) ||
            FAILED(commands->Close()) ||
            FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&fence)))) return false;
        event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!event) return false;
        textureDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; textureDesc.Width = Width; textureDesc.Height = Height;
        textureDesc.DepthOrArraySize = textureDesc.MipLevels = 1; textureDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM; textureDesc.SampleDesc.Count = 1;
        UINT64 bytes = 0; device->GetCopyableFootprints(&textureDesc, 0, 1, 0, &footprint, nullptr, nullptr, &bytes);
        if (footprint.Footprint.RowPitch != Width * 4 || bytes < Bytes) return false;
        return true;
    }

    // Reserve the CPU upload buffer only if GPU sharing cannot be used.
    bool ensureCpuUpload() {
        if (upload) return mapped != nullptr;
        UINT64 bytes = 0;
        device->GetCopyableFootprints(&textureDesc, 0, 1, 0, &footprint, nullptr, nullptr, &bytes);
        if (footprint.Footprint.RowPitch != Width * 4 || bytes < Bytes) return false;
        D3D12_HEAP_PROPERTIES properties{}; properties.Type = D3D12_HEAP_TYPE_UPLOAD; properties.CreationNodeMask = properties.VisibleNodeMask = 1;
        D3D12_RESOURCE_DESC buffer{}; buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; buffer.Width = bytes; buffer.Height = 1;
        buffer.DepthOrArraySize = buffer.MipLevels = 1; buffer.SampleDesc.Count = 1; buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
            __uuidof(ID3D12Resource), reinterpret_cast<void**>(&upload)))) return false;
        D3D12_RANGE noRead{0, 0}; return SUCCEEDED(upload->Map(0, &noRead, reinterpret_cast<void**>(&mapped)));
    }

    bool setupSharedGpu() {
        if (!root || !pipeline || !host->vram_stats) return false;
        D3D12_HEAP_PROPERTIES properties{}; properties.Type = D3D12_HEAP_TYPE_DEFAULT; properties.CreationNodeMask = properties.VisibleNodeMask = 1;
        D3D12_RESOURCE_DESC source = textureDesc;
        source.Width = CaptureHeight; source.Height = CaptureHeight; source.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        source.Flags = static_cast<D3D12_RESOURCE_FLAGS>(D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS);
        if (FAILED(device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_SHARED, &source, D3D12_RESOURCE_STATE_COMMON,
            nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&shared))) ||
            FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_SHARED, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&sharedFence))) ||
            FAILED(device->CreateSharedHandle(shared, nullptr, GENERIC_ALL, nullptr, &sharedHandle)) ||
            FAILED(device->CreateSharedHandle(sharedFence, nullptr, GENERIC_ALL, nullptr, &sharedFenceHandle))) return false;
        sharedEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!sharedEvent) return false;
        D3D12_DESCRIPTOR_HEAP_DESC heap{}; heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV; heap.NumDescriptors = 2; heap.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(device->CreateDescriptorHeap(&heap, __uuidof(ID3D12DescriptorHeap), reinterpret_cast<void**>(&views)))) return false;
        auto output = textureDesc; output.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        for (auto& slot : pool) {
            if (FAILED(device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&slot.texture)))) return false;
        }
        D3D12_HEAP_PROPERTIES uploadHeap{}; uploadHeap.Type = D3D12_HEAP_TYPE_UPLOAD; uploadHeap.CreationNodeMask = uploadHeap.VisibleNodeMask = 1;
        D3D12_RESOURCE_DESC strip{}; strip.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; strip.Width = ToolbarBytes;
        strip.Height = 1; strip.DepthOrArraySize = strip.MipLevels = 1; strip.SampleDesc.Count = 1; strip.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        D3D12_RANGE noRead{0,0};
        if (FAILED(device->CreateCommittedResource(&uploadHeap,D3D12_HEAP_FLAG_NONE,&strip,D3D12_RESOURCE_STATE_GENERIC_READ,nullptr,
            __uuidof(ID3D12Resource),reinterpret_cast<void**>(&toolbarUpload))) || FAILED(toolbarUpload->Map(0,&noRead,reinterpret_cast<void**>(&toolbarMapped)))) return false;
        std::memset(toolbarMapped, 0, ToolbarBytes);
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{}; srv.Format = DXGI_FORMAT_B8G8R8A8_UNORM; srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; srv.Texture2D.MipLevels = 1;
        device->CreateShaderResourceView(shared, &srv, views->GetCPUDescriptorHandleForHeapStart());
        const LUID luid = device->GetAdapterLuid();
        int64_t packedLuid = (static_cast<int64_t>(luid.HighPart) * 4294967296ll) + luid.LowPart;
        auto* metadata = reinterpret_cast<unsigned char*>(memory) + GpuMetadata;
        std::memcpy(metadata + 8, &packedLuid, sizeof packedLuid);
        const uint64_t th = reinterpret_cast<uint64_t>(sharedHandle), fh = reinterpret_cast<uint64_t>(sharedFenceHandle);
        std::memcpy(metadata + 16, &th, sizeof th); std::memcpy(metadata + 24, &fh, sizeof fh);
        std::memcpy(metadata, &GpuMagic, sizeof GpuMagic);
        QueryPerformanceFrequency(&clockFrequency);
        log("BrowserWebView2: GPU shared surface, fence, and eight reusable frame textures ready");
        return true;
    }

    void recyclePending(ID3D12Resource* resource) {
        for (auto& slot : pool) if (slot.texture == resource) { slot.state.store(Free, std::memory_order_release); return; }
        resource->Release();
    }

    void recycleRetired() {
        bool outstanding = false;
        for (auto& slot : pool) { const int state = slot.state.load(std::memory_order_acquire); if (state == Retired || state == Waiting) { outstanding = true; break; } }
        if (!outstanding) return;
        const ULONGLONG now = GetTickCount64();
        if (now < nextRetireCheck) return;
        nextRetireCheck = now + 50;
        rg_vram_stats stats{}; stats.struct_size = sizeof stats;
        if (host->vram_stats(&stats) != 0 || !stats.frame || stats.fence_completed == UINT64_MAX) return;
        // REDGraph 0.7.3 retires at host frame + 2. Apply the same fence rule,
        // conservatively tagging frames after they leave the engine consumers.
        for (auto& slot : pool) {
            const int state = slot.state.load(std::memory_order_acquire);
            if (state == Retired) { slot.after = stats.frame + 2; slot.state.store(Waiting, std::memory_order_release); }
            else if (state == Waiting && stats.fence_completed >= slot.after) slot.state.store(Free, std::memory_order_release);
        }
    }

    void transition(ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
        D3D12_RESOURCE_BARRIER b{}; b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after}; commands->ResourceBarrier(1, &b);
    }

    void updateToolbar(int orientation) {
        const DWORD acquired = WaitForSingleObject(mutex, 0);
        if (acquired == WAIT_ABANDONED) {ReleaseMutex(mutex);return;}
        if (acquired != WAIT_OBJECT_0) return;
        uint64_t revision=0;
        const auto* bytes = reinterpret_cast<const uint8_t*>(memory);
        std::memcpy(&revision, bytes + 3240, sizeof revision);
        int labelOrientation = 0;
        std::memcpy(&labelOrientation, bytes + 3248, sizeof labelOrientation);
        if (revision && labelOrientation == orientation && revision != toolbarRevision) {
            std::memcpy(toolbarMapped, bytes + HeaderBytes + Bytes, ToolbarBytes);
            toolbarRevision = revision; toolbarOrientation = labelOrientation;
        }
        ReleaseMutex(mutex);
    }

    bool processSharedGpu() {
        if (sharedFence->GetCompletedValue() == UINT64_MAX) return false;
        if (gpuInFlight) {
            if (sharedFence->GetCompletedValue() < submittedEven) return true;
            LARGE_INTEGER end{}; QueryPerformanceCounter(&end);
            const double ms = (end.QuadPart - conversionStart.QuadPart) * 1000.0 / clockFrequency.QuadPart;
            conversionMs += ms; if (ms > maxConversionMs) maxConversionMs = ms;
            publishFrame(gpuInFlight->texture, gpuInFlight->orientation.load(), gpuInFlight->fullscreen.load());
            gpuInFlight = nullptr; ++gpuFrames;
            if (gpuFrames == 1 || gpuFrames % 120 == 0) {
                char line[200]; std::snprintf(line, sizeof line, "BrowserWebView2: GPU frames=%llu poolDrops=%llu convert+fence avg=%.2fms max=%.2fms",
                    static_cast<unsigned long long>(gpuFrames), static_cast<unsigned long long>(poolDrops), conversionMs / gpuFrames, maxConversionMs); log(line);
            }
        }
        recycleRetired();
        const uint64_t ready = lastSharedEven + 1;
        if (sharedFence->GetCompletedValue() < ready) return true;
        PoolSlot* selected = nullptr;
        for (auto& slot : pool) {
            int expected = Free;
            if (slot.state.compare_exchange_strong(expected, InUse)) { selected = &slot; break; }
        }
        if (!selected) { // GPU consumer is behind; acknowledge/drop this capture without ever blocking the render thread.
            ++poolDrops; lastSharedEven = ready + 1;
            return SUCCEEDED(sharedFence->Signal(lastSharedEven));
        }
        const int orientation = InterlockedCompareExchange(&memory->frameOrientation, 0, 0);
        if (orientation < 0 || orientation > 2) { selected->state.store(Free); lastSharedEven = ready + 1; return SUCCEEDED(sharedFence->Signal(lastSharedEven)); }
        selected->orientation.store(orientation, std::memory_order_release);
        const bool fullscreen = InterlockedCompareExchange(&memory->frameFullscreen, 0, 0) == 1;
        selected->fullscreen.store(fullscreen, std::memory_order_release);
        if (!fullscreen) updateToolbar(orientation);
        if (FAILED(allocator->Reset()) || FAILED(commands->Reset(allocator, nullptr))) return false;
        constexpr auto readState = static_cast<D3D12_RESOURCE_STATES>(D3D12_RESOURCE_STATE_COPY_SOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        if (selected->written) transition(selected->texture, readState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        transition(shared, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{}; uav.Format = DXGI_FORMAT_R8G8B8A8_UNORM; uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        auto cpu = views->GetCPUDescriptorHandleForHeapStart(); cpu.ptr += device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        device->CreateUnorderedAccessView(selected->texture, nullptr, &uav, cpu);
        commands->SetDescriptorHeaps(1, &views); commands->SetComputeRootSignature(root); commands->SetPipelineState(pipeline);
        commands->SetComputeRootDescriptorTable(0, views->GetGPUDescriptorHandleForHeapStart());
        const UINT rect[]{0, 0, Width, Height, static_cast<UINT>(3 + orientation)}; commands->SetComputeRoot32BitConstants(1, 5, rect, 0);
        commands->Dispatch((Width + 7) / 8, (Height + 7) / 8, 1);
        if (!fullscreen && toolbarRevision && toolbarOrientation == orientation) {
            transition(selected->texture, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
            D3D12_TEXTURE_COPY_LOCATION from{}; from.pResource=toolbarUpload; from.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            if (orientation == 0) from.PlacedFootprint.Footprint={DXGI_FORMAT_R8G8B8A8_UNORM,Width,ToolbarHeight,1,Width*4};
            else from.PlacedFootprint.Footprint={DXGI_FORMAT_R8G8B8A8_UNORM,ToolbarHeight,Height,1,LandscapeToolbarPitch};
            D3D12_TEXTURE_COPY_LOCATION to{};to.pResource=selected->texture;to.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            commands->CopyTextureRegion(&to,orientation == 2 ? Width-ToolbarHeight : 0,orientation == 0 ? Height-ToolbarHeight : 0,0,&from,nullptr);
            transition(selected->texture, D3D12_RESOURCE_STATE_COPY_DEST, readState);
        } else transition(selected->texture, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, readState);
        transition(shared, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        if (FAILED(commands->Close())) return false;
        QueryPerformanceCounter(&conversionStart);
        ID3D12CommandList* lists[]{commands}; queue->ExecuteCommandLists(1, lists);
        submittedEven = ready + 1; lastSharedEven = submittedEven;
        gpuInFlight = selected; selected->written = true;
        return SUCCEEDED(queue->Signal(sharedFence, submittedEven));
    }

    bool readNewFrame() {
        const DWORD locked = WaitForSingleObject(mutex, 0);
        if (locked == WAIT_ABANDONED) { ReleaseMutex(mutex); return false; }
        if (locked != WAIT_OBJECT_0) return false;
        const uint64_t seq = memory->sequence;
        const bool changed = seq != 0 && seq != lastSequence;
        if (changed) {
            std::memcpy(mapped + footprint.Offset, reinterpret_cast<const uint8_t*>(memory) + HeaderBytes, Bytes);
            cpuOrientation = memory->frameOrientation;
            cpuFullscreen = memory->frameFullscreen == 1;
            lastSequence = seq;
        }
        ReleaseMutex(mutex);
        return changed;
    }

    bool uploadFrame() {
        D3D12_HEAP_PROPERTIES properties{}; properties.Type = D3D12_HEAP_TYPE_DEFAULT; properties.CreationNodeMask = properties.VisibleNodeMask = 1;
        ID3D12Resource* texture = nullptr;
        if (FAILED(device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &textureDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
            __uuidof(ID3D12Resource), reinterpret_cast<void**>(&texture)))) return false;
        if (FAILED(allocator->Reset()) || FAILED(commands->Reset(allocator, nullptr))) { texture->Release(); return false; }
        D3D12_TEXTURE_COPY_LOCATION from{}; from.pResource = upload; from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; from.PlacedFootprint = footprint;
        D3D12_TEXTURE_COPY_LOCATION to{}; to.pResource = texture; to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        commands->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        D3D12_RESOURCE_BARRIER transition{}; transition.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        transition.Transition = {texture, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST,
            static_cast<D3D12_RESOURCE_STATES>(D3D12_RESOURCE_STATE_COPY_SOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)};
        commands->ResourceBarrier(1, &transition);
        if (FAILED(commands->Close())) { texture->Release(); return false; }
        ID3D12CommandList* lists[]{commands}; queue->ExecuteCommandLists(1, lists);
        inFlight = true;
        const uint64_t serial = ++fenceValue;
        if (FAILED(queue->Signal(fence, serial)) || FAILED(fence->SetEventOnCompletion(serial, event)) || WaitForSingleObject(event, 3000) != WAIT_OBJECT_0) return false;
        inFlight = false;
        publishFrame(texture, cpuOrientation, cpuFullscreen);
        if (serial == 1 || serial % 30 == 0) {
            char line[130]; std::snprintf(line, sizeof line, "BrowserWebView2: uploaded live frame %llu (capture %llu)", static_cast<unsigned long long>(serial), static_cast<unsigned long long>(lastSequence)); log(line);
        }
        return true;
    }

    void run() {
        while (!stopping.load() && !requested.load()) Sleep(25);
        if (stopping.load()) return;
        if (!createTransport() || !createUploader()) { error("BrowserWebView2: frame producer initialization failed"); cleanup(); return; }
        if (!setupSharedGpu()) log("BrowserWebView2: direct GPU frame transport unavailable; staging fallback enabled");
        if (!launchHost()) { error("BrowserWebView2: frame producer initialization failed"); cleanup(); return; }
        while (!stopping.load()) {
            const bool active = requested.load(std::memory_order_acquire) && (!phoneRaised || *phoneRaised == 1);
            InterlockedExchange(&memory->desiredOrientation, desiredOrientation.load(std::memory_order_acquire));
            InterlockedExchange(&memory->backgroundAudio, backgroundAudio.load(std::memory_order_acquire) ? 1 : 0);
            InterlockedExchange(&memory->enabled, active ? 1 : 0);
            const LONG status = InterlockedCompareExchange(&memory->status, 0, 0);
            if (status != previousStatus) { previousStatus = status; char line[90]; std::snprintf(line, sizeof line, "BrowserWebView2: helper status=%ld", status); log(line); }
            if (WaitForSingleObject(process, 0) == WAIT_OBJECT_0) { error("BrowserWebView2: helper exited"); break; }
            const LONG mode = InterlockedCompareExchange(reinterpret_cast<volatile LONG*>(reinterpret_cast<unsigned char*>(memory) + GpuMode), 0, 0);
            if (mode == 1 && sharedFence) {
                if (!active && !gpuInFlight && sharedFence->GetCompletedValue() < lastSharedEven + 1) {
                    Sleep(100);
                    continue;
                }
                if (!processSharedGpu()) { error("BrowserWebView2: shared GPU conversion failed"); break; }
            } else if (active && mode != 1 && (mode == -1 || !sharedFence)) {
                if (!ensureCpuUpload() || (readNewFrame() && !uploadFrame())) { error("BrowserWebView2: fallback frame upload failed"); break; }
            }
            if (mode == 1 && sharedEvent) {
                const uint64_t desired = gpuInFlight ? submittedEven : lastSharedEven + 1;
                if (sharedFence->GetCompletedValue() < desired) {
                    if (armedSharedValue != desired) {
                        if (FAILED(sharedFence->SetEventOnCompletion(desired, sharedEvent))) { error("BrowserWebView2: shared fence notification failed"); break; }
                        armedSharedValue = desired;
                    }
                    WaitForSingleObject(sharedEvent, 25);
                }
            } else Sleep(active ? 8 : 100);
        }
        cleanup();
    }

    void cleanup() {
        if (memory) InterlockedExchange(&memory->enabled, -1);
        if (process) {
            if (WaitForSingleObject(process, 2000) != WAIT_OBJECT_0 && !browserJob) TerminateProcess(process, 0);
            CloseHandle(process);
        }
        if (browserJob) { CloseHandle(browserJob); browserJob = nullptr; }
        AcquireSRWLockExclusive(&inputLock);
        if (memory) { UnmapViewOfFile(memory); memory = nullptr; }
        ReleaseSRWLockExclusive(&inputLock);
        if (mapping) CloseHandle(mapping);
        if (mutex) CloseHandle(mutex);
        if (sharedEvent) CloseHandle(sharedEvent);
        if (sharedHandle) CloseHandle(sharedHandle);
        if (sharedFenceHandle) CloseHandle(sharedFenceHandle);
        if (inFlight || gpuInFlight) return; // Retain GPU resources if a failed fence cannot guarantee completion.
        if (toolbarUpload) {if(toolbarMapped)toolbarUpload->Unmap(0,nullptr);toolbarUpload->Release();}
        if (views) views->Release();
        if (sharedFence) sharedFence->Release();
        if (shared) shared->Release();
        // The engine may still reference pooled frames during game shutdown;
        // intentionally retain their allocation until process termination.
        if (upload) { if (mapped) upload->Unmap(0, nullptr); upload->Release(); }
        if (commands) commands->Release();
        if (allocator) allocator->Release();
        if (queue) queue->Release();
        if (fence) fence->Release();
        if (event) CloseHandle(event);
    }
};

