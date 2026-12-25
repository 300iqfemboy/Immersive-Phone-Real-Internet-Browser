// Live browser projection for the exact Immersive Phone 1.5.9 / 2.50 DLL.
// The existing phone renderer owns the physical texture. Replace its contents
// while the Browser application is selected.
#include <windows.h>
#include <bcrypt.h>
#include <d3d12.h>
#include <RED4ext/Common.hpp>
#include <RED4ext/Api/ApiVersion.hpp>
#include <RED4ext/Api/v1/EMainReason.hpp>
#include <RED4ext/Api/v1/PluginHandle.hpp>
#include <RED4ext/Api/v1/PluginInfo.hpp>
#include <RED4ext/Api/v1/Runtime.hpp>
#include <RED4ext/Api/v1/Sdk.hpp>
#include <RED4ext/Api/v1/Version.hpp>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include "rg_host.h"
#include "shared_hud_bytecode.h"
#include "browser_frame_bridge.h"
#include "browser_home_tile.h"
#include "browser_input.h"
#include "browser_arm_turn.h"

namespace {
constexpr UINT W = 1024, H = 1976;
constexpr std::array<uint32_t, 4> colors{0xFF1B13ED, 0xFF22DE12, 0xFFED3612, 0xFF14E8E8};
constexpr uint32_t background = 0xFF131019, marker = 0xFFFFFFFF;
constexpr size_t textureSlot = 0x9F2D0, uploadedFlag = 0x9F29F;
constexpr size_t uploadIndex = 0x9F310, raisedFlag = 0x9F532, focusedFlag = 0x9F569;
constexpr unsigned char expectedHash[32]{
  0x86,0xB7,0x51,0x61,0x48,0xD2,0x9B,0xD8,0x04,0xAA,0x0E,0x5D,0x76,0xF4,0xE3,0xD0,
  0xFA,0xFB,0x0C,0x86,0x63,0x10,0x79,0x91,0x7D,0x27,0x10,0x6F,0xF1,0x0B,0x16,0x07};
const rg_host* host = nullptr;
unsigned char* phone = nullptr;
ID3D12Device* device = nullptr;
ID3D12Resource* uploads = nullptr;
ID3D12Resource* backup = nullptr;
std::array<ID3D12Resource*, 4> frameTextures{};
ID3D12RootSignature* hudRoot = nullptr;
ID3D12PipelineState* hudPipeline = nullptr;
rg_handle sceneColorFlow = 0;
int presentedPhase = -1;
std::atomic<bool> hudLogged{false};
std::atomic<bool> hudErrorLogged{false};
std::atomic<DXGI_FORMAT> checkedHudFormat{DXGI_FORMAT_UNKNOWN};
std::atomic<ID3D12Resource*> hudSource{nullptr};
std::atomic<int> hudOrientation{0};
std::atomic<bool> hudFullscreen{false};
int browserCurrentOrientation = 0;
bool browserCurrentFullscreen = false;
BrowserFrameBridge browserBridge;
BrowserHomeTile homeTile;
BrowserInputController browserInput;
BrowserArmTurn browserArmTurn;
bool armTurnAvailable=false;
bool pistolMode=false;
bool pistolLandscape=false;
float pistolProgress=0;
ULONGLONG pistolTick=0;
int reportedPistolStatus=0;
ULONGLONG nextPistolReport=0;
wchar_t homeRequestPath[32768]{};
wchar_t pistolReadyPath[32768]{};
wchar_t leftGripPath[32768]{};
ULONGLONG nextGripRead=0;
bool gripEditorOpen=false;
void readLeftGrip(ULONGLONG now,bool editor) {
    if (!leftGripPath[0]) return;
    // Only poll while adjusting. Sample again when CET closes and on draw.
    if (editor==gripEditorOpen && now<nextGripRead) return;
    gripEditorOpen=editor;
    nextGripRead=now+60;
    HANDLE f=CreateFileW(leftGripPath,GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_WRITE,
                        nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr);
    if (f==INVALID_HANDLE_VALUE) return;
    char buf[160]{};
    DWORD size=0;
    const bool read=ReadFile(f,buf,sizeof(buf)-1,&size,nullptr);
    CloseHandle(f);
    if(!read || size<4 || std::strcmp(buf+size-4," end")!=0) return;
    float x,y,z,pitch,yaw,roll;
    if(std::sscanf(buf,"1 %f %f %f %f %f %f",&x,&y,&z,&pitch,&yaw,&roll)==6) {
        browserArmTurn.setLeftGrip(x,y,z,pitch,yaw,roll);
        if(!editor) nextGripRead=now+1500;
    }
}
bool projectionHudVisible = false;
bool previousCommaDown = false;
bool previousSlashDown = false, backgroundAudio = false;
bool previousOrientationDown = false, landscapeRequested = false;
int configuredOrientationKey = 0, appliedOrientation = 0;
ULONGLONG nextOrientationRead = 0;
wchar_t orientationRequestPath[32768]{}, orientationAppliedPath[32768]{};
wchar_t poseTuningPath[32768]{};
bool cetOverlayOpen = false;
ID3D12Resource* browserCurrent = nullptr;
wchar_t browserHostPath[32768]{};
std::atomic<uint64_t> hudAttempts{0};
std::atomic<uint64_t> hudDispatches{0};
std::atomic<ULONGLONG> nextHudReport{0};
D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
UINT64 stride = 0;
SRWLOCK lock = SRWLOCK_INIT;
std::atomic<bool> ready{false};
int lastSlot = -1;
bool substituted = false;
ID3D12Resource* substitutedTarget = nullptr;
bool backupReadable = false;
bool projectionBackedUp = false;
ID3D12Resource* backupTarget = nullptr;
ULONGLONG nextBackupTime = 0;
uint64_t adoptedFrames = 0, phoneTextureCopies = 0, backupTextureCopies = 0;
ULONGLONG nextPhoneReport = 0;
bool firstLogged = false;
bool errorLogged = false;
bool browserRequested = false;
bool browserActive = false;
ULONGLONG nextControlRead = 0;
ULONGLONG controlExpiresAt = 0;
int lastPublishedPhase = -2;
wchar_t presentationPath[32768]{};
wchar_t presentationTempPath[32768]{};
wchar_t controlPath[32768]{};
bool viewLogged = false;

void requestLandscape(bool landscape) {
    if (landscapeRequested == landscape || !orientationRequestPath[0]) return;
    if (landscape && !armTurnAvailable) { host->log(RG_LOG_ERROR, "BrowserOrientation: verified arm/hand calls unavailable"); return; }
    HANDLE file = CreateFileW(orientationRequestPath, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    DWORD written = 0; const char state[2]{landscape ? '1' : '0', '\n'};
    const bool ok = WriteFile(file, state, sizeof state, &written, nullptr) && written == sizeof state;
    CloseHandle(file);
    if (!ok) return;
    landscapeRequested = landscape;
    browserArmTurn.request(landscape);
    host->log(RG_LOG_INFO, landscape ? "BrowserOrientation: landscape pose requested" : "BrowserOrientation: portrait pose requested");
}
void updateOrientation(bool held, DWORD pid, DWORD thread) {
    if (!held) {
        requestLandscape(false);
        if (appliedOrientation != 0) { appliedOrientation = 0; browserBridge.setOrientation(0); }
        return;
    }
    const HKL layout = GetKeyboardLayout(thread);
    const auto mapping = VkKeyScanExW(L']', layout);
    const int key = configuredOrientationKey ? configuredOrientationKey : mapping == -1 ? VK_OEM_6 : LOBYTE(mapping);
    const wchar_t character = static_cast<wchar_t>(MapVirtualKeyExW(key, MAPVK_VK_TO_CHAR, layout) & 0xffff);
    browserInput.setOrientationKey(key, character);
    const bool down = (GetAsyncKeyState(key) & 0x8000) != 0;
    if (down && !previousOrientationDown && pid == GetCurrentProcessId() &&
        !(GetAsyncKeyState(VK_CONTROL) & 0x8000) && !(GetAsyncKeyState(VK_SHIFT) & 0x8000) && !(GetAsyncKeyState(VK_MENU) & 0x8000)) {
        if (pistolMode) pistolLandscape=!pistolLandscape;
        else requestLandscape(!landscapeRequested);
    }
    previousOrientationDown = down;
    const auto now = GetTickCount64();
    if (pistolMode) {
        // Mirrored hand turns clockwise. Never publish into the regular
        // portrait, landscape or car pose files from a pistol session.
        const float dt=static_cast<float>((std::min)(now-pistolTick,ULONGLONG(65)))/440.0f;
        pistolTick=now;
        pistolProgress=std::clamp(pistolProgress+(pistolLandscape?dt:-dt),0.0f,1.0f);
        browserArmTurn.setPistolTurn(pistolProgress*pistolProgress*(3.0f-2.0f*pistolProgress));
        const int direction=pistolProgress>=.5f ? 1 : 0;
        if (direction!=appliedOrientation) {
            appliedOrientation=direction;
            browserBridge.setOrientation(direction);
        }
        return;
    }
    if (now < nextOrientationRead) return;
    nextOrientationRead = now + 80;
    HANDLE tuning = CreateFileW(poseTuningPath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (tuning != INVALID_HANDLE_VALUE) {
        char record[192]{};
        DWORD length=0;
        if (ReadFile(tuning,record,sizeof(record)-1,&length,nullptr)) {
            int version=0, editor=0;
            float armRoll=0, pitch=0, yaw=0, roll=0, blend=0.8f;
            if (std::sscanf(record,"%d %d %f %f %f %f %f",&version,&editor,&armRoll,&pitch,&yaw,&roll,&blend)==7 && version==1) {
                browserArmTurn.setTuning(armRoll,pitch,yaw,roll,blend);
            }
        }
        CloseHandle(tuning);
    }
    static int reportedForearm = 0;
    const int forearm = browserArmTurn.forearmStatus();
    if (forearm != reportedForearm) {
        reportedForearm = forearm;
        host->log(RG_LOG_INFO, forearm > 0
            ? "BrowserOrientation: mapped forearm twist applied with wrist compensation"
            : "BrowserOrientation: named forearm unavailable; using verified shoulder/hand correction");
    }
    HANDLE file = CreateFileW(orientationAppliedPath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    char value = '0'; DWORD size = 0; bool valid = ReadFile(file, &value, 1, &size, nullptr) && size == 1; CloseHandle(file);
    if (valid && value >= '0' && value <= '2' && appliedOrientation != value - '0') {
        appliedOrientation = value - '0'; browserBridge.setOrientation(appliedOrientation);
        char line[96]; std::snprintf(line, sizeof line, "BrowserOrientation: pose transition layout direction=%d", appliedOrientation); host->log(RG_LOG_INFO,line);
    }
}

void logError(const char* message) {
    if (!errorLogged) { errorLogged = true; host->log(RG_LOG_ERROR, message); }
}

bool matchesPhone(HMODULE mod) {
    wchar_t filename[32768]{};
    if (!GetModuleFileNameW(mod, filename, static_cast<DWORD>(std::size(filename)))) return false;
    HANDLE file = CreateFileW(filename, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    bool ok = GetFileSizeEx(file, &size) && size.QuadPart == 661504;
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    unsigned char digest[32]{};
    if (ok) ok = BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) >= 0;
    if (ok) ok = BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) >= 0;
    std::array<unsigned char, 16384> buffer{};
    DWORD n = 0, total = 0;
    while (ok) {
        if (!ReadFile(file, buffer.data(), static_cast<DWORD>(buffer.size()), &n, nullptr)) { ok = false; break; }
        if (!n) break;
        total += n;
        ok = BCryptHashData(hash, buffer.data(), n, 0) >= 0;
    }
    if (ok) ok = total == 661504 && BCryptFinishHash(hash, digest, sizeof digest, 0) >= 0 &&
                 std::memcmp(digest, expectedHash, sizeof digest) == 0;
    if (hash) BCryptDestroyHash(hash);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    CloseHandle(file);
    return ok;
}

template<typename T> T value(size_t offset) {
    T result{};
    std::memcpy(&result, phone + offset, sizeof result);
    return result;
}

bool browserThreadOpen() {
    // Same verified message-mode and thread flag as BrowserHomeTile's back handler.
    return value<int>(0x993E4) == 1 && value<uint8_t>(0x993F8) != 0;
}

UINT readCetOverlayKey(const wchar_t* filename) {
    HANDLE file=CreateFileW(filename,GENERIC_READ,FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr);
    if (file==INVALID_HANDLE_VALUE) return 0;
    // CET's binding file is normally a few kilobytes. Read it once at startup.
    char data[65536]{};
    DWORD count=0;
    const bool ok=ReadFile(file,data,sizeof(data)-1,&count,nullptr);
    CloseHandle(file);
    if (!ok || count==sizeof(data)-1) return 0;
    const char* field=std::strstr(data,"\"overlay_key\"");
    if (!field) return 0;
    field=std::strchr(field,':');
    if (!field) return 0;
    char* end=nullptr;
    const uint64_t encoded=std::strtoull(field+1,&end,10);
    if (end==field+1) return 0;
    // CET 1.38.0 encodes up to four 16-bit keys in order, most significant first.
    // Pass through single-key bindings only; multi-key chords can use comma first.
    const UINT key=static_cast<UINT>(encoded>>48);
    return key && key<=0xff && (encoded&0x0000ffffffffffffull)==0 ? key : 0;
}

// The Lua producer renews the active Browser lease once per second. CET's
// overlay can pause Lua updates; retain an already active session through that
// pause as long as the actual phone and message thread remain open.
bool readBrowserRequest(bool threadOpen) {
    const ULONGLONG now = GetTickCount64();
    if (now < nextControlRead) return browserRequested;
    nextControlRead = now + 100;
    bool requested = browserRequested && (now < controlExpiresAt ||
        (cetOverlayOpen && browserActive && threadOpen));
    HANDLE file = CreateFileW(controlPath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file != INVALID_HANDLE_VALUE) {
        FILETIME written{}, current{};
        char state[3]{};
        DWORD count = 0;
        GetSystemTimeAsFileTime(&current);
        ULARGE_INTEGER stamp{}, clock{};
        if (GetFileTime(file, nullptr, nullptr, &written)) {
            stamp.LowPart = written.dwLowDateTime; stamp.HighPart = written.dwHighDateTime;
            clock.LowPart = current.dwLowDateTime; clock.HighPart = current.dwHighDateTime;
            if (clock.QuadPart >= stamp.QuadPart && clock.QuadPart - stamp.QuadPart < 25000000ull &&
                ReadFile(file, state, sizeof state, &count, nullptr) && count == sizeof state && state[2] == '\n' &&
                (state[1] == '0' || state[1] == '1')) {
                cetOverlayOpen = state[1] == '1';
                if (state[0] == '1') {
                    requested = true;
                    controlExpiresAt = now + (25000000ull - (clock.QuadPart - stamp.QuadPart)) / 10000ull;
                } else if (state[0] == '0') {
                    requested = false;
                    controlExpiresAt = 0;
                }
            }
        }
        CloseHandle(file);
    }
    if (requested != browserRequested) {
        browserRequested = requested;
        host->log(RG_LOG_INFO, requested ? "Browser: selection received" : "Browser: selection cleared or expired");
    }
    return browserRequested;
}

// Publish only the most recently recorded physical frame description. No image
// data is transferred to disk; the HUD uses this exact palette and marker slot.
void publishPresentation(int phase) {
    presentedPhase = phase;
    if (phase == lastPublishedPhase) return;
    char record[128]{};
    const int length = std::snprintf(record, sizeof record, "%d %u %u %u %u %u %u %u %u\n",
        phase, W, H, colors[0], colors[1], colors[2], colors[3], background, marker);
    if (length <= 0 || length >= static_cast<int>(sizeof record)) return;
    HANDLE file = CreateFileW(presentationTempPath, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    const bool ok = WriteFile(file, record, static_cast<DWORD>(length), &written, nullptr) && written == static_cast<DWORD>(length);
    CloseHandle(file);
    if (ok && MoveFileExW(presentationTempPath, presentationPath, MOVEFILE_REPLACE_EXISTING)) {
        lastPublishedPhase = phase;
        char message[80]; std::snprintf(message, sizeof message, "PhoneScreenProbe: presented marker phase=%d", phase);
        host->log(RG_LOG_INFO, message);
    }
}

void barrier(ID3D12GraphicsCommandList* list, ID3D12Resource* target,
             D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {target, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
    list->ResourceBarrier(1, &b);
}

// Immutable GPU frame textures are initialized on a dedicated direct queue and
// fenced before the engine can read them. The physical copy and HUD shader then
// reference the very same resource, in compatible read-only states.
bool initializeSharedFrames(const D3D12_RESOURCE_DESC& tex, const D3D12_HEAP_PROPERTIES& heap) {
    constexpr auto readState = static_cast<D3D12_RESOURCE_STATES>(D3D12_RESOURCE_STATE_COPY_SOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    for (auto& frame : frameTextures) {
        if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &tex,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&frame)))) return false;
    }
    ID3D12CommandQueue* queue = nullptr;
    ID3D12CommandAllocator* allocator = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    D3D12_COMMAND_QUEUE_DESC queueDesc{};
    queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    bool ok = SUCCEEDED(device->CreateCommandQueue(&queueDesc, __uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&queue))) &&
        SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), reinterpret_cast<void**>(&allocator))) &&
        SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, nullptr,
            __uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void**>(&list))) &&
        SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&fence)));
    HANDLE completed = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    ok = ok && completed;
    if (ok) {
        for (UINT phase = 0; phase < frameTextures.size(); ++phase) {
            D3D12_TEXTURE_COPY_LOCATION src{};
            src.pResource = uploads; src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            src.PlacedFootprint = footprint; src.PlacedFootprint.Offset += stride * phase;
            D3D12_TEXTURE_COPY_LOCATION dst{};
            dst.pResource = frameTextures[phase]; dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
            barrier(list, dst.pResource, D3D12_RESOURCE_STATE_COPY_DEST, readState);
        }
        ok = SUCCEEDED(list->Close());
        if (ok) {
            ID3D12CommandList* lists[]{list};
            queue->ExecuteCommandLists(1, lists);
            ok = SUCCEEDED(queue->Signal(fence, 1)) && SUCCEEDED(fence->SetEventOnCompletion(1, completed)) &&
                WaitForSingleObject(completed, 10000) == WAIT_OBJECT_0;
            // On device removal or a timeout, keep submitted resources alive and
            // leave the diagnostic disabled rather than releasing in-flight work.
            if (!ok) return false;
        }
    }
    if (completed) CloseHandle(completed);
    if (fence) fence->Release();
    if (list) list->Release();
    if (allocator) allocator->Release();
    if (queue) queue->Release();
    if (ok) { uploads->Release(); uploads = nullptr; }
    return ok;
}

bool initializeHudPipeline() {
    D3D12_DESCRIPTOR_RANGE ranges[2]{};
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[0].NumDescriptors = 1;
    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    ranges[1].NumDescriptors = 1;
    ranges[1].OffsetInDescriptorsFromTableStart = 1;
    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[0].DescriptorTable = {2, ranges};
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[1].Constants = {0, 0, 5};
    D3D12_ROOT_SIGNATURE_DESC rootDesc{};
    rootDesc.NumParameters = 2; rootDesc.pParameters = params;
    ID3DBlob* serialized = nullptr;
    if (FAILED(D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, nullptr))) return false;
    const HRESULT result = device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(),
        __uuidof(ID3D12RootSignature), reinterpret_cast<void**>(&hudRoot));
    serialized->Release();
    if (FAILED(result)) return false;
    D3D12_COMPUTE_PIPELINE_STATE_DESC pso{};
    pso.pRootSignature = hudRoot;
    pso.CS = {sharedHudBytecode, sizeof sharedHudBytecode};
    return SUCCEEDED(device->CreateComputePipelineState(&pso, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&hudPipeline)));
}

void onDevice(void*, void* native) {
    device = static_cast<ID3D12Device*>(native);
    if (!device) return;
    D3D12_RESOURCE_DESC tex{};
    tex.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    tex.Width = W; tex.Height = H; tex.DepthOrArraySize = 1; tex.MipLevels = 1;
    tex.Format = DXGI_FORMAT_R8G8B8A8_UNORM; tex.SampleDesc.Count = 1;
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT; heap.CreationNodeMask = 1; heap.VisibleNodeMask = 1;
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &tex,
        D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&backup)))) {
        logError("PhoneScreenProbe: backup allocation failed"); return;
    }
    // The immutable color bars exist only in the standalone diagnostic harness.
    // A live game launch allocates the browser's frame pool on first activation.
    if (!browserHostPath[0]) {
        UINT64 bytes = 0;
        device->GetCopyableFootprints(&tex, 0, 1, 0, &footprint, nullptr, nullptr, &bytes);
        stride = (bytes + 511) & ~511ull;
        if (!stride || footprint.Footprint.RowPitch < W * 4) { logError("PhoneScreenProbe: invalid upload footprint"); return; }
        D3D12_RESOURCE_DESC buffer{};
        buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        buffer.Width = stride * 4; buffer.Height = 1; buffer.DepthOrArraySize = 1;
        buffer.MipLevels = 1; buffer.SampleDesc.Count = 1; buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        heap.Type = D3D12_HEAP_TYPE_UPLOAD;
        if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&uploads)))) {
            logError("PhoneScreenProbe: upload allocation failed"); return;
        }
        uint8_t* mapped = nullptr;
        D3D12_RANGE noRead{0, 0};
        if (FAILED(uploads->Map(0, &noRead, reinterpret_cast<void**>(&mapped)))) { logError("PhoneScreenProbe: Map failed"); return; }
        for (UINT phase = 0; phase < 4; ++phase) {
            for (UINT y = 0; y < H; ++y) {
                auto* row = reinterpret_cast<uint32_t*>(mapped + stride * phase + footprint.Offset + y * footprint.Footprint.RowPitch);
                for (UINT x = 0; x < W; ++x) {
                    uint32_t color = background;
                    if (y < H * 7 / 8) color = colors[x / (W / 4)];
                    else if (y >= H * 9 / 10 && x / (W / 4) == phase) color = marker;
                    row[x] = color;
                }
            }
        }
        uploads->Unmap(0, nullptr);
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        if (!initializeSharedFrames(tex, heap)) { logError("PhoneScreenProbe: shared GPU frame initialization failed"); return; }
    }
    if (!initializeHudPipeline()) host->log(RG_LOG_ERROR, "PhoneScreenProbe: HUD pipeline failed; physical test remains available");
    if (browserHostPath[0] && !browserBridge.start(device, host, browserHostPath, hudRoot, hudPipeline, phone ? phone + raisedFlag : nullptr)) {
        host->log(RG_LOG_ERROR, "BrowserWebView2: unable to start frame worker");
    }
    if (browserHostPath[0] && !homeTile.create(device)) host->log(RG_LOG_ERROR, "BrowserHome: icon allocation failed");
    ready.store(true, std::memory_order_release);
    host->log(RG_LOG_INFO, "Browser: GPU buffers ready; live WebView2 opens with the app");
}

uint32_t onPhoneDraw(void*, const rg_node_info* info) {
    if (!ready.load(std::memory_order_acquire) || !info || info->declare || !info->cmdlist) return 0;
    if (!TryAcquireSRWLockExclusive(&lock)) return 0;
    struct Unlock { ~Unlock() { ReleaseSRWLockExclusive(&lock); } } unlock;
    if (errorLogged || info->view != 0) return 0;
    auto* list = static_cast<ID3D12GraphicsCommandList*>(info->cmdlist);
    if (list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) return 0;
    int slot = value<int>(uploadIndex);
    if (slot < 0 || slot > 3) return 0;
    const bool fresh = lastSlot >= 0 && slot != lastSlot;
    lastSlot = slot;
    if (fresh && !viewLogged) {
        viewLogged = true;
        char msg[120]; std::snprintf(msg, sizeof msg, "PhoneScreenProbe: observed native upload, view=%u", info->view);
        host->log(RG_LOG_INFO, msg);
    }
    const bool raised = value<uint8_t>(raisedFlag) == 1;
    // Read only the signature in the verified 1.5.9 arm settings. The pose
    // itself is consumed from the synchronized snapshot on the animation thread.
    const float mode=raised && browserArmTurn.pistolAvailable() ? value<float>(0x9ACF8) : 0.f;
    const bool pistol=raised && mode>=4.375f &&
        BrowserArmTurn::pistolMarker(value<float>(0x9ACF0),value<float>(0x9ACF4),mode);
    if (pistolMode!=pistol) {
        pistolMode=pistol;
        nextGripRead=0;
        pistolLandscape=false;
        pistolProgress=0;
        pistolTick=GetTickCount64();
        nextPistolReport=pistolTick+750;
        reportedPistolStatus=-100;
        browserArmTurn.setPistolTurn(0);
        projectionHudVisible=!pistol;
        if (appliedOrientation!=0) { appliedOrientation=0; browserBridge.setOrientation(0); }
        host->log(RG_LOG_INFO,pistol ? "TikTokPistol: dual session started, HUD hidden" : "TikTokPistol: dual session ended");
    }
    if (pistol) readLeftGrip(GetTickCount64(),mode==4.5f);
    if (pistol && GetTickCount64()>=nextPistolReport) {
        nextPistolReport=GetTickCount64()+3000;
        const int status=browserArmTurn.pistolStatus();
        if(status!=reportedPistolStatus) {
            char note[112]; std::snprintf(note,sizeof note,"TikTokPistol: left pose result=%d (1/2=camera 3/4=head 5/6=chest)",status);
            host->log(status>0?RG_LOG_INFO:RG_LOG_ERROR,note);
            reportedPistolStatus=status;
        }
    }
    if (!raised) {
        homeTile.noteBrowserOpen(false);
        updateOrientation(false, 0, 0);
        browserInput.setEditorActive(false);
        browserRequested = false;
        controlExpiresAt = 0;
        if (browserActive || presentedPhase != -1 || projectionBackedUp || substituted) {
            browserActive = false;
            browserBridge.setActive(false);
            browserInput.setActive(false);
            projectionBackedUp = false;
            if (substituted && !fresh && backupReadable && value<uint8_t>(uploadedFlag) && value<ID3D12Resource*>(textureSlot) == substitutedTarget) {
                barrier(list, substitutedTarget, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
                list->CopyResource(substitutedTarget, backup);
                barrier(list, substitutedTarget, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            }
            substituted = false;
            hudSource.store(nullptr, std::memory_order_release);
            publishPresentation(-1);
        }
        return 0;
    }
    if (!value<uint8_t>(uploadedFlag)) {
        return 0;
    }
    DWORD pid = 0;
    const HWND foreground = GetForegroundWindow();
    const DWORD thread = foreground ? GetWindowThreadProcessId(foreground, &pid) : 0;
    const bool threadOpen = browserThreadOpen();
    const bool requested = !pistol && readBrowserRequest(threadOpen);
    if (pistol) cetOverlayOpen=mode==4.5f;
    // The app's selected lease and actual open thread are authoritative.
    // The transient focused-app byte can change when CET acquires input.
    const bool allowed = pistol || (requested && threadOpen);
    if (homeTile.takeRequest() && !pistol && homeRequestPath[0] && value<uint8_t>(raisedFlag)) {
        HANDLE request = CreateFileW(homeRequestPath, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (request != INVALID_HANDLE_VALUE) {
            DWORD written = 0; WriteFile(request, "1\n", 2, &written, nullptr); CloseHandle(request);
            if (written == 2) host->log(RG_LOG_INFO, "BrowserHome: launch requested");
        }
    }
    homeTile.noteBrowserOpen(allowed);
    if (allowed && !browserActive && !pistol) {
        projectionHudVisible = true;
        host->log(RG_LOG_INFO, "Browser: live projection activated automatically");
    }
    browserActive = allowed;
    const bool held = browserActive;
    const auto commaMapping = VkKeyScanExW(L',', GetKeyboardLayout(thread));
    const int commaKey = commaMapping == -1 ? VK_OEM_COMMA : LOBYTE(commaMapping);
    const bool commaDown = (GetAsyncKeyState(commaKey) & 0x8000) != 0;
    if (commaDown && !previousCommaDown && held && !cetOverlayOpen && pid == GetCurrentProcessId()) {
        projectionHudVisible = !projectionHudVisible;
        host->log(RG_LOG_INFO, projectionHudVisible ? "BrowserInput: HUD visible" : "BrowserInput: HUD hidden");
    }
    previousCommaDown = commaDown;
    const auto slashMapping = VkKeyScanExW(L'/', GetKeyboardLayout(thread));
    const int slashKey = slashMapping == -1 ? VK_OEM_2 : LOBYTE(slashMapping);
    const bool slashDown = (GetAsyncKeyState(slashKey) & 0x8000) != 0;
    // Leave slash available for addresses and text while the HUD captures input.
    if (slashDown && !previousSlashDown && held && !projectionHudVisible && !cetOverlayOpen && pid == GetCurrentProcessId()) {
        backgroundAudio = !backgroundAudio;
        browserBridge.setBackgroundAudio(backgroundAudio);
        host->log(RG_LOG_INFO, backgroundAudio ? "BrowserAudio: background playback enabled" : "BrowserAudio: background playback disabled");
    }
    previousSlashDown = slashDown;
    updateOrientation(held, pid, thread);
    browserInput.setEditorActive(pistol || (held && cetOverlayOpen));
    browserInput.setActive(held && projectionHudVisible && browserCurrent != nullptr && !cetOverlayOpen);
    browserBridge.setActive(held);
    if (!held) { hudSource.store(nullptr, std::memory_order_release); projectionBackedUp = false; }
    if (fresh) substituted = false; // native upload replaced the previously projected frame
    if (!held && !substituted) {
        publishPresentation(-1);
        homeTile.render(list, value<ID3D12Resource*>(textureSlot), fresh);
        return 0;
    }
    auto* target = value<ID3D12Resource*>(textureSlot);
    if (!target) return 0;
    const auto d = target->GetDesc();
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.Width != W || d.Height != H ||
        d.Format != DXGI_FORMAT_R8G8B8A8_UNORM || d.MipLevels != 1 || d.DepthOrArraySize != 1 || d.SampleDesc.Count != 1) {
        logError("PhoneScreenProbe: phone texture description mismatch; refusing copy"); return 0;
    }
    if (!held) {
        if (substituted && substitutedTarget == target && backupReadable) {
            barrier(list, target, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
            list->CopyResource(target, backup);
            barrier(list, target, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            substituted = false;
            host->log(RG_LOG_INFO, "PhoneScreenProbe: restored original image");
        }
        publishPresentation(-1);
        return 0;
    }
    // Keep the native screen backup from the most recent unmodified upload.
    // Between native uploads, later browser frames can replace the projected
    // image in place without overwriting that backup or rebuilding the journal.
    if (!fresh && (!substituted || substitutedTarget != target)) return 0;
    int incomingOrientation = browserCurrentOrientation;
    bool incomingFullscreen = browserCurrentFullscreen;
    auto* incoming = browserBridge.takeFrame(&incomingOrientation,&incomingFullscreen);
    if (!incoming && !browserCurrent) return 0;
    auto* nextFrame = incoming ? incoming : browserCurrent;
    if (!fresh && !incoming) {
        hudSource.store(projectionHudVisible ? browserCurrent : nullptr, std::memory_order_release);
        return 0;
    }
    if (fresh) {
        const auto now = GetTickCount64();
        // Native phone uploads can occur every render frame. The normal UI is
        // restored by its next upload; retain a recent backup for immediate
        // deactivation without paying for a second 8 MiB GPU copy every frame.
        if (!projectionBackedUp || backupTarget != target || now >= nextBackupTime) {
            if (backupReadable) barrier(list, backup, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
            barrier(list, target, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE);
            list->CopyResource(backup, target);
            barrier(list, backup, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
            backupReadable = projectionBackedUp = true;
            backupTarget = target; nextBackupTime = now + 1000; ++backupTextureCopies;
            barrier(list, target, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        } else barrier(list, target, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
    } else {
        barrier(list, target, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
    }
    list->CopyResource(target, nextFrame);
    ++phoneTextureCopies;
    if (incoming) ++adoptedFrames;
    barrier(list, target, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    substituted = true; substitutedTarget = target;
    auto* previous = browserCurrent;
    browserCurrent = nextFrame;
    if (incoming) {
        browserCurrentOrientation = incomingOrientation;
        browserCurrentFullscreen = incomingFullscreen;
    }
    hudOrientation.store(browserCurrentOrientation, std::memory_order_release);
    hudFullscreen.store(browserCurrentFullscreen, std::memory_order_release);
    hudSource.store(projectionHudVisible ? browserCurrent : nullptr, std::memory_order_release);
    if (previous && previous != browserCurrent) browserBridge.releaseConsumed(previous);
    if (presentedPhase != 4) publishPresentation(4);
    const auto now = GetTickCount64();
    if (now >= nextPhoneReport) {
        nextPhoneReport = now + 5000;
        char line[160]; std::snprintf(line, sizeof line, "BrowserWebView2: adopted=%llu physicalCopies=%llu backupCopies=%llu",
            static_cast<unsigned long long>(adoptedFrames), static_cast<unsigned long long>(phoneTextureCopies), static_cast<unsigned long long>(backupTextureCopies));
        host->log(RG_LOG_INFO, line);
    }
    if (!firstLogged) { firstLogged = true; host->log(RG_LOG_INFO, "PhoneScreenProbe: first live WebView2 frame recorded on real phone texture"); }
    return 0;
}

void hudError(const char* reason) {
    if (!hudErrorLogged.exchange(true)) host->log(RG_LOG_ERROR, reason);
}

DXGI_FORMAT typedUavFormat(DXGI_FORMAT format) {
    switch (format) {
        case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
        case DXGI_FORMAT_R32G32B32A32_TYPELESS: return DXGI_FORMAT_R32G32B32A32_FLOAT;
        default: return format;
    }
}

uint32_t onHudDraw(void*, const rg_node_info* info) {
    if (!info || info->declare || info->view != 0 || !info->cmdlist || !ready.load(std::memory_order_acquire) || !hudPipeline) return 0;
    // The phone's render callbacks can run concurrently with this pass. Their
    // lock protects uploads and control-file reads; the HUD must never skip a
    // frame waiting on it. The selected frame is immutable and published atomically.
    auto* source = hudSource.load(std::memory_order_acquire);
    if (!source) return 0;
    hudAttempts.fetch_add(1, std::memory_order_relaxed);
    auto* list = static_cast<ID3D12GraphicsCommandList*>(info->cmdlist);
    if (list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) return 0;
    auto* target = static_cast<ID3D12Resource*>(host->flow_texture(sceneColorFlow, nullptr));
    if (!target) { hudError("PhoneScreenProbe: final scene color unresolved in HUD node"); return 0; }
    const auto desc = target->GetDesc();
    const DXGI_FORMAT format = typedUavFormat(desc.Format);
    D3D12_FEATURE_DATA_FORMAT_SUPPORT support{format};
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.SampleDesc.Count != 1 || desc.DepthOrArraySize != 1 ||
        desc.Width < 640 || desc.Height < 480 || !(desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) ||
        (checkedHudFormat.load(std::memory_order_relaxed) != format &&
          (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof support)) ||
           !(support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE)))) {
        char message[180]; std::snprintf(message, sizeof message, "PhoneScreenProbe: scene color unsuitable: %llux%u format=%u flags=%u", desc.Width, desc.Height, desc.Format, desc.Flags);
        hudError(message); return 0;
    }
    checkedHudFormat.store(format, std::memory_order_relaxed);
    rg_descriptors descriptors{};
    if (!host->gpu_descriptors(2, &descriptors) || descriptors.count < 2) {
        hudError("PhoneScreenProbe: engine HUD descriptors unavailable"); return 0;
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    device->CreateShaderResourceView(source, &srv, {static_cast<SIZE_T>(descriptors.cpu)});
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.Format = format; uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    device->CreateUnorderedAccessView(target, nullptr, &uav, {static_cast<SIZE_T>(descriptors.cpu + descriptors.increment)});
    if (!host->flow_transition(sceneColorFlow, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)) {
        hudError("PhoneScreenProbe: HUD scene color transition refused"); return RG_PASS_TOUCHED_STATE;
    }
    const int orientation = browserBridge.orientationOf(source, hudOrientation.load(std::memory_order_acquire));
    const bool fullscreen = browserBridge.fullscreenOf(source, hudFullscreen.load(std::memory_order_acquire));
    const UINT width = orientation ? (std::min)(static_cast<UINT>(desc.Width * 2 / 5), desc.Height * 2 / 3 * H / W) : desc.Height * 2 / 3 * W / H;
    const UINT height = orientation ? width * W / H : desc.Height * 2 / 3;
    const UINT rect[5]{static_cast<UINT>(desc.Width / 20), desc.Height / 10, width, height, static_cast<UINT>(orientation)};
    browserInput.setRect(static_cast<UINT>(desc.Width), desc.Height, rect[0], rect[1], width, height, orientation, fullscreen);
    list->SetComputeRootSignature(hudRoot);
    list->SetPipelineState(hudPipeline);
    list->SetComputeRootDescriptorTable(0, {descriptors.gpu});
    list->SetComputeRoot32BitConstants(1, 5, rect, 0);
    list->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
    D3D12_RESOURCE_BARRIER ordering{};
    ordering.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; ordering.UAV.pResource = target;
    list->ResourceBarrier(1, &ordering);
    hudDispatches.fetch_add(1, std::memory_order_relaxed);
    if (!hudLogged.exchange(true)) {
        char message[160]; std::snprintf(message, sizeof message, "PhoneScreenProbe: shared GPU HUD recorded source=%p target=%p format=%u", source, target, format);
        host->log(RG_LOG_INFO, message);
    }
    const auto now = GetTickCount64();
    auto next = nextHudReport.load(std::memory_order_relaxed);
    if (now >= next && nextHudReport.compare_exchange_strong(next, now + 10000)) {
        char message[150]; std::snprintf(message, sizeof message,
            "PhoneScreenProbe: native HUD attempts=%llu dispatches=%llu",
            static_cast<unsigned long long>(hudAttempts.load()), static_cast<unsigned long long>(hudDispatches.load()));
        host->log(RG_LOG_INFO, message);
    }
    return RG_PASS_TOUCHED_STATE;
}

void initialize(const rg_host* api, void*) {
    host = api;
    if (!host || host->version != RG_HOST_API_VERSION || host->struct_size < offsetof(rg_host, vram_stats) + sizeof(host->vram_stats) || !host->retire) return;
    HMODULE mod = GetModuleHandleW(L"PhysicalPhoneDisplay.dll");
    if (!mod || !matchesPhone(mod)) { host->log(RG_LOG_ERROR, "PhoneScreenProbe: unsupported phone DLL hash; inactive"); return; }
    phone = reinterpret_cast<unsigned char*>(mod);
    armTurnAvailable = browserArmTurn.install(phone);
    if (browserArmTurn.pistolAvailable()) host->log(RG_LOG_INFO,"TikTokPistol: verified left pose dispatch installed");
    else host->log(RG_LOG_ERROR,"TikTokPistol: pose dispatch unavailable");
    if (armTurnAvailable) host->log(RG_LOG_INFO, "BrowserOrientation: verified counterclockwise arm and hand turn installed");
    else host->log(RG_LOG_ERROR, "BrowserOrientation: arm/hand hook unavailable; landscape disabled");
    homeTile.initialize(phone);
    browserInput.initialize(&browserBridge, host, phone, &homeTile);
    if (!GetModuleFileNameW(nullptr, controlPath, static_cast<DWORD>(std::size(controlPath)))) return;
    wchar_t* slash = std::wcsrchr(controlPath, L'\\');
    if (!slash) return;
    *slash = 0;
    constexpr wchar_t helperSuffix[] = L"\\..\\..\\red4ext\\plugins\\ZBrowserPhoneTextureProbe\\BrowserWebView2Host\\BrowserWebView2Host.exe";
    if (std::wcslen(controlPath) + std::size(helperSuffix) > std::size(browserHostPath)) return;
    std::wcscpy(browserHostPath, controlPath);
    std::wcscat(browserHostPath, helperSuffix);
    constexpr wchar_t suffix[] = L"\\plugins\\cyber_engine_tweaks\\mods\\BrowserPhase1\\";
    if (std::wcslen(controlPath) + std::size(suffix) + 32 > std::size(controlPath)) return;
    std::wcscat(controlPath, suffix);
    wchar_t cetBindings[32768]{};
    std::wcscpy(cetBindings,controlPath);
    wchar_t* cetModDirectory=std::wcsstr(cetBindings,L"mods\\BrowserPhase1\\");
    if (cetModDirectory) {
        std::wcscpy(cetModDirectory,L"bindings.json");
        const UINT overlayKey=readCetOverlayKey(cetBindings);
        browserInput.setCetOverlayKey(overlayKey);
        if (overlayKey) host->log(RG_LOG_INFO,"BrowserInput: preserving CET overlay shortcut");
    }
    // Separate mailboxes live in PhysicalPhone's own CET directory.
    std::wcscpy(orientationRequestPath, controlPath);
    wchar_t* modDirectory = std::wcsstr(orientationRequestPath, L"BrowserPhase1\\");
    if (modDirectory) {
        std::wcscpy(modDirectory, L"PhysicalPhone\\browser_orientation.state");
        std::wcscpy(orientationAppliedPath, controlPath);
        std::wcscpy(std::wcsstr(orientationAppliedPath, L"BrowserPhase1\\"), L"PhysicalPhone\\browser_orientation.applied");
        std::wcscpy(poseTuningPath, controlPath);
        std::wcscpy(std::wcsstr(poseTuningPath, L"BrowserPhase1\\"), L"PhysicalPhone\\browser_pose_tune.state");
        DeleteFileW(orientationAppliedPath);
        landscapeRequested = true; requestLandscape(false);
    }
    wchar_t orientationConfig[32768]{}; std::wcscpy(orientationConfig, controlPath);
    std::wcscat(orientationConfig, L"browser_orientation.ini");
    configuredOrientationKey = GetPrivateProfileIntW(L"Browser", L"OrientationVK", 0, orientationConfig);
    if (configuredOrientationKey < 0 || configuredOrientationKey > 255) configuredOrientationKey = 0;
    std::wcscpy(homeRequestPath, controlPath);
    std::wcscat(homeRequestPath, L"browser_home.state");
    DeleteFileW(homeRequestPath);
    std::wcscpy(presentationPath, controlPath);
    std::wcscpy(presentationTempPath, controlPath);
    std::wcscat(presentationPath, L"screen_presentation.state");
    std::wcscat(presentationTempPath, L"screen_presentation.tmp");
    std::wcscat(controlPath, L"screen_probe.state");
    publishPresentation(-1);
    sceneColorFlow = host->flow_register("Browser shared texture HUD scene color", 0x3d7e6258u);
    if (sceneColorFlow <= 0 || host->node_wrap("CRenderNode_DrawHUD", nullptr, onHudDraw, nullptr) <= 0) {
        host->log(RG_LOG_ERROR, "PhoneScreenProbe: HUD node registration refused");
        sceneColorFlow = 0;
    }
    if (host->node_wrap("CRenderNode_RenderElements", onPhoneDraw, nullptr, nullptr) <= 0 || host->device_ready(onDevice, nullptr) < 0) {
        host->log(RG_LOG_ERROR, "PhoneScreenProbe: host refused registration"); return;
    }
    if (browserArmTurn.pistolAvailable()) {
        std::wcscpy(pistolReadyPath,controlPath);
        if (auto* tail=std::wcsstr(pistolReadyPath,L"BrowserPhase1\\")) {
            std::wcscpy(tail,L"TikTokPistol\\pose_0910.ready");
            std::wcscpy(leftGripPath,pistolReadyPath);
            std::wcscpy(std::wcsrchr(leftGripPath,L'\\')+1,L"hand_live.state");
            HANDLE gate=CreateFileW(pistolReadyPath,GENERIC_WRITE,FILE_SHARE_READ,nullptr,CREATE_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr);
            if (gate!=INVALID_HANDLE_VALUE) {
                DWORD written{};
                constexpr char token[]="IPB-left-0910\n";
                WriteFile(gate,token,sizeof(token)-1,&written,nullptr);
                CloseHandle(gate);
            } else host->log(RG_LOG_ERROR,"TikTokPistol: CET activation file unavailable");
        } else pistolReadyPath[0]=0;
    }
    host->log(RG_LOG_INFO, "PhoneScreenProbe: exact PhysicalPhoneDisplay 1.5.9 verified, registered after original renderer");
}
}

RED4EXT_C_EXPORT bool RED4EXT_CALL Main(RED4ext::v1::PluginHandle h, RED4ext::v1::EMainReason reason, const RED4ext::v1::Sdk* sdk) {
    if (reason == RED4ext::v1::EMainReason::Load && rg_host_when_ready(initialize, nullptr) < 0)
        sdk->logger->Error(h, "PhoneScreenProbe: REDGraph unavailable");
    if (reason == RED4ext::v1::EMainReason::Unload) {
        if (pistolReadyPath[0]) DeleteFileW(pistolReadyPath);
        browserArmTurn.shutdown(); homeTile.shutdown(); browserInput.shutdown(); browserBridge.stop();
    }
    return true;
}
RED4EXT_C_EXPORT void RED4EXT_CALL Query(RED4ext::v1::PluginInfo* info) {
    info->name = L"ZBrowser Phone Screen Probe"; info->author = L"Browser Phase 1";
    info->version = RED4EXT_V1_SEMVER(0, 9, 10); info->runtime = RED4EXT_V1_RUNTIME_VERSION_2_50;
    info->sdk = RED4EXT_V1_SDK_VERSION_CURRENT;
}
RED4EXT_C_EXPORT uint32_t RED4EXT_CALL Supports() { return RED4EXT_API_VERSION_1; }
