#pragma once
#include <windows.h>
#include <windowsx.h>
#include <atomic>
#include <cstdint>

// Version 2.50 input cursor call verified against CET 1.38.0's native
// SetTrapInputInImGui implementation and pinned RED4ext game-engine layout.
class BrowserInputController {
public:
    void initialize(BrowserFrameBridge* frames, const rg_host* api, unsigned char* verifiedPhone, BrowserHomeTile* tile = nullptr) { bridge = frames; host = api; phoneModule = verifiedPhone; instance = this; homeTile = tile; if (tile) installPhoneInputFilter(); }
    void setRect(UINT sceneWidth, UINT sceneHeight, UINT left, UINT top, UINT width, UINT height, int orientation = 0, bool fullscreen = false) {
        sceneW.store(sceneWidth); sceneH.store(sceneHeight); rectX.store(left); rectY.store(top); rectW.store(width); rectH.store(height);
        viewportMode.store(orientation + (fullscreen ? 4 : 0));
    }
    void setOrientationKey(int key, wchar_t character) { orientationKey.store(key); orientationCharacter.store(character); }
    void setCetOverlayKey(UINT key) { cetOverlayKey.store(key, std::memory_order_relaxed); }
    void setEditorActive(bool enabled) { editorSuppressPhoneInput.store(enabled, std::memory_order_release); }
    void setActive(bool enabled) {
        if (enabled && !window) attach();
        if (!window) return;
        if (requested.exchange(enabled) != enabled) PostMessageW(window, ToggleMessage, 0, 0);
    }
    void shutdown() {
        setActive(false);
        setEditorActive(false);
        suppressPhoneInput.store(false);
        restorePhoneInputFilter();
        if (window && previous && reinterpret_cast<WNDPROC>(GetWindowLongPtrW(window, GWLP_WNDPROC)) == wndProc) {
            SendMessageTimeoutW(window, ToggleMessage, 0, 0, SMTO_ABORTIFHUNG, 250, nullptr);
            SetWindowLongPtrW(window, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(previous));
        }
    }
private:
    using Resolve = uintptr_t (*)(uint32_t);
    using Cursor = void (*)(void*, uint64_t, bool);
    using KeyState = SHORT (WINAPI*)(int);
    static constexpr UINT ToggleMessage = WM_APP + 0x4b7;
    static constexpr uint32_t EngineHash = 0x97F209D6, CursorHash = 2130646213UL;
    static constexpr uint64_t nameHash(const char* text) {
        uint64_t hash = 14695981039346656037ull;
        for (; *text; ++text) { hash ^= static_cast<unsigned char>(*text); hash *= 1099511628211ull; }
        return hash;
    }
    inline static BrowserInputController* instance = nullptr;
    BrowserFrameBridge* bridge = nullptr;
    BrowserHomeTile* homeTile = nullptr;
    const rg_host* host = nullptr;
    unsigned char* phoneModule = nullptr;
    void** phoneKeySlot = nullptr;
    KeyState originalPhoneKeyState = nullptr;
    std::atomic<bool> suppressPhoneInput{false};
    std::atomic<bool> editorSuppressPhoneInput{false};
    std::atomic<uint64_t> suppressedPolls{0};
    HWND window = nullptr;
    WNDPROC previous = nullptr;
    Resolve resolve = nullptr;
    Cursor forceCursor = nullptr;
    uintptr_t engineGlobal = 0;
    std::atomic<bool> requested{false};
    bool capturing = false;
    bool failed = false;
    int mouseButtons = 0;
    int cursorShowAdjustments = 0;
    std::atomic<int> viewportMode{0}, orientationKey{0};
    std::atomic<UINT> cetOverlayKey{0};
    std::atomic<wchar_t> orientationCharacter{0};
    std::atomic<UINT> sceneW{0}, sceneH{0}, rectX{0}, rectY{0}, rectW{0}, rectH{0};

    static BOOL CALLBACK findWindow(HWND window, LPARAM output) {
        DWORD pid = 0; GetWindowThreadProcessId(window, &pid);
        wchar_t name[128]{};
        if (pid != GetCurrentProcessId() || !RealGetWindowClassW(window, name, static_cast<UINT>(std::size(name))) || std::wcscmp(name, L"W2ViewportClass") != 0) return TRUE;
        *reinterpret_cast<HWND*>(output) = window; return FALSE;
    }
    // The exact hash-verified PhysicalPhoneDisplay.dll imports USER32
    // GetAsyncKeyState at RVA 0x76638. Disassembly shows Enter at 0x10c74,
    // Backspace at 0x10ca5, plus arrows and other navigation polling this slot.
    // Only this module's import is redirected; the game, CET and this plugin's
    // own projection/orientation checks continue using their original Windows API.
    static SHORT WINAPI filteredPhoneKeyState(int key) {
        auto* controller = instance;
        if (!controller || !controller->originalPhoneKeyState) return 0;
        if (controller->suppressPhoneInput.load(std::memory_order_acquire) ||
            controller->editorSuppressPhoneInput.load(std::memory_order_acquire)) {
            controller->suppressedPolls.fetch_add(1, std::memory_order_relaxed);
            return 0;
        }
        const SHORT state = controller->originalPhoneKeyState(key);
        return controller->homeTile ? controller->homeTile->filter(key, state) : state;
    }
    bool installPhoneInputFilter() {
        if (phoneKeySlot) return true;
        if (!phoneModule) return false;
        auto** slot = reinterpret_cast<void**>(phoneModule + 0x76638);
        const auto user32 = GetModuleHandleW(L"user32.dll");
        auto* expected = user32 ? reinterpret_cast<void*>(GetProcAddress(user32, "GetAsyncKeyState")) : nullptr;
        if (!expected || *slot != expected) {
            host->log(RG_LOG_ERROR, "BrowserInput: verified phone import changed before key-filter installation");
            return false;
        }
        originalPhoneKeyState = reinterpret_cast<KeyState>(expected);
        DWORD protection = 0;
        if (!VirtualProtect(slot, sizeof(*slot), PAGE_READWRITE, &protection)) return false;
        auto* prior = InterlockedCompareExchangePointer(slot, reinterpret_cast<void*>(filteredPhoneKeyState), expected);
        DWORD ignored = 0; VirtualProtect(slot, sizeof(*slot), protection, &ignored);
        if (prior != expected) return false;
        phoneKeySlot = slot;
        host->log(RG_LOG_INFO, "BrowserInput: isolated Immersive Phone key polling");
        return true;
    }
    void restorePhoneInputFilter() {
        if (!phoneKeySlot || GetModuleHandleW(L"PhysicalPhoneDisplay.dll") != reinterpret_cast<HMODULE>(phoneModule)) return;
        DWORD protection = 0;
        if (!VirtualProtect(phoneKeySlot, sizeof(*phoneKeySlot), PAGE_READWRITE, &protection)) return;
        InterlockedCompareExchangePointer(phoneKeySlot, reinterpret_cast<void*>(originalPhoneKeyState), reinterpret_cast<void*>(filteredPhoneKeyState));
        DWORD ignored = 0; VirtualProtect(phoneKeySlot, sizeof(*phoneKeySlot), protection, &ignored);
        phoneKeySlot = nullptr;
    }
    void attach() {
        if (failed) return;
        HWND found = nullptr; EnumWindows(findWindow, reinterpret_cast<LPARAM>(&found));
        if (!found) return;
        const auto red4ext = GetModuleHandleW(L"RED4ext.dll");
        resolve = red4ext ? reinterpret_cast<Resolve>(GetProcAddress(red4ext, "RED4ext_ResolveAddress")) : nullptr;
        if (!resolve) { failed = true; host->log(RG_LOG_ERROR, "BrowserInput: RED4ext address resolver unavailable"); return; }
        engineGlobal = resolve(EngineHash); forceCursor = reinterpret_cast<Cursor>(resolve(CursorHash));
        if (!engineGlobal || !forceCursor) { failed = true; host->log(RG_LOG_ERROR, "BrowserInput: 2.50 cursor address not resolved"); return; }
        previous = reinterpret_cast<WNDPROC>(GetWindowLongPtrW(found, GWLP_WNDPROC));
        if (!previous) return;
        SetLastError(0);
        auto prior = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(found, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(wndProc)));
        if (!prior) { failed = true; host->log(RG_LOG_ERROR, "BrowserInput: game window input hook failed"); return; }
        previous = prior; window = found;
        host->log(RG_LOG_INFO, "BrowserInput: verified game window hooked");
    }
    static bool readable(const void* pointer, size_t bytes) {
        if (!pointer) return false;
        MEMORY_BASIC_INFORMATION info{};
        if (!VirtualQuery(pointer, &info, sizeof info) || info.State != MEM_COMMIT ||
            (info.Protect & (PAGE_NOACCESS | PAGE_GUARD))) return false;
        const auto address = reinterpret_cast<uintptr_t>(pointer);
        const auto base = reinterpret_cast<uintptr_t>(info.BaseAddress);
        return address >= base && bytes <= info.RegionSize && address - base <= info.RegionSize - bytes;
    }
    void apply(bool active) {
        if (active == capturing) return;
        // Match CET 1.38.0's actual cursor implementation: it invokes the verified
        // ForceCursor function on the game engine's input system, not on HWND.
        // The input system HWND can differ from the subclassed W2ViewportClass.
        auto** global = reinterpret_cast<unsigned char**>(engineGlobal);
        auto* engine = readable(global, sizeof(*global)) ? *global : nullptr;
        auto* input = readable(engine, 0xF0 + sizeof(void*)) ? *reinterpret_cast<unsigned char**>(engine + 0xF0) : nullptr;
        if (!readable(input, 0x180)) {
            if (active) host->log(RG_LOG_ERROR, "BrowserInput: resolved engine input context unavailable");
            return;
        }
        if (!active) {
            while (cursorShowAdjustments > 0) { ShowCursor(FALSE); --cursorShowAdjustments; }
        }
        if (active && !installPhoneInputFilter()) {
            host->log(RG_LOG_ERROR, "BrowserInput: phone key isolation could not be enabled");
            return;
        }
        suppressPhoneInput.store(active, std::memory_order_release);
        forceCursor(input, nameHash("ImmersivePhoneBrowser"), active);
        capturing = active;
        if (active) {
            ClipCursor(nullptr);
            SetCursor(LoadCursorW(nullptr, IDC_ARROW));
            CURSORINFO info{}; info.cbSize = sizeof info;
            if (GetCursorInfo(&info) && !(info.flags & CURSOR_SHOWING)) {
                for (int i = 0; i < 16; ++i) {
                    const int count = ShowCursor(TRUE); ++cursorShowAdjustments;
                    if (count >= 0) break;
                }
            }
            info = {}; info.cbSize = sizeof info; GetCursorInfo(&info);
            char line[160]; std::snprintf(line, sizeof line, "BrowserInput: cursor acquired, visible=%u, viewport=%p, engine HWND=%p, adjustments=%d",
                !!(info.flags & CURSOR_SHOWING), window, *reinterpret_cast<HWND*>(input + 0x178), cursorShowAdjustments);
            host->log(RG_LOG_INFO, line);
        } else {
            char line[120]; std::snprintf(line, sizeof line, "BrowserInput: normal game input restored; suppressed phone polls=%llu",
                static_cast<unsigned long long>(suppressedPolls.exchange(0)));
            host->log(RG_LOG_INFO, line);
        }
        mouseButtons = 0;
    }
    static int modifiers() {
        return ((GetKeyState(VK_MENU) & 0x8000) ? 1 : 0) | ((GetKeyState(VK_CONTROL) & 0x8000) ? 2 : 0) |
            ((GetKeyState(VK_SHIFT) & 0x8000) ? 8 : 0);
    }
    bool screenPoint(int x, int y, int mode, int& browserX, int& browserY) const {
        RECT client{}; if (!GetClientRect(window, &client) || client.right <= 0 || client.bottom <= 0) return false;
        const UINT width = rectW.load(), height = rectH.load(); if (!width || !height) return false;
        const int sx = static_cast<int>(static_cast<int64_t>(x) * sceneW.load() / client.right) - static_cast<int>(rectX.load());
        const int sy = static_cast<int>(static_cast<int64_t>(y) * sceneH.load() / client.bottom) - static_cast<int>(rectY.load());
        if (sx < 0 || sy < 0 || sx >= static_cast<int>(width) || sy >= static_cast<int>(height)) return false;
        const bool landscape = (mode & 3) != 0;
        browserX = static_cast<int>(static_cast<int64_t>(sx) * (landscape ? 988 : 512) / width);
        browserY = static_cast<int>(static_cast<int64_t>(sy) * (landscape ? 512 : 988) / height); return true;
    }
    void dispatchMouse(UINT message, WPARAM wp, LPARAM lp) {
        POINT point{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        if (message == WM_MOUSEWHEEL || message == WM_MOUSEHWHEEL) ScreenToClient(window, &point);
        int x = 0, y = 0;
        const int mode = viewportMode.load();
        const bool inside = screenPoint(point.x, point.y, mode, x, y);
        int type = 1, detail = 0;
        switch (message) {
            case WM_LBUTTONDOWN: type = 2; detail = 1; break;
            case WM_LBUTTONUP: type = 3; detail = 1; break;
            case WM_RBUTTONDOWN: type = 2; detail = 2; break;
            case WM_RBUTTONUP: type = 3; detail = 2; break;
            case WM_MBUTTONDOWN: type = 2; detail = 4; break;
            case WM_MBUTTONUP: type = 3; detail = 4; break;
            case WM_MOUSEWHEEL: type = 4; detail = -GET_WHEEL_DELTA_WPARAM(wp); break;
            case WM_MOUSEMOVE: break;
            default: return;
        }
        if (type == 2 && inside) mouseButtons |= detail;
        if (type == 3) { if (!(mouseButtons & detail)) return; mouseButtons &= ~detail; }
        type += 16 * mode;
        if (inside) bridge->sendInput({type, x, y, detail, modifiers(), mouseButtons});
        else if (type % 16 == 3) bridge->sendInput({type, -1, -1, detail, modifiers(), mouseButtons});
    }
    static LRESULT CALLBACK wndProc(HWND hwnd, UINT message, WPARAM wp, LPARAM lp) {
        auto* self = instance;
        if (!self || !self->previous) return DefWindowProcW(hwnd, message, wp, lp);
        if (message == ToggleMessage) { self->apply(self->requested.load()); return 0; }
        if (message == WM_KILLFOCUS || message == WM_CLOSE || message == WM_NCDESTROY) self->apply(false);
        if (message == WM_SETFOCUS && self->requested.load()) self->apply(true);
        if (self->capturing) {
            if (message >= WM_MOUSEFIRST && message <= WM_MOUSELAST) { self->dispatchMouse(message, wp, lp); return 0; }
            if (message == WM_KEYDOWN || message == WM_KEYUP || message == WM_SYSKEYDOWN || message == WM_SYSKEYUP || message == WM_CHAR) {
                // Comma is reserved for HUD toggle. The existing game layout is
                // checked by native polling; never inject this control into a page.
                const bool orientationControl = message == WM_CHAR ? wp == static_cast<WPARAM>(self->orientationCharacter.load()) : wp == static_cast<WPARAM>(self->orientationKey.load());
                const UINT cetKey=self->cetOverlayKey.load(std::memory_order_relaxed);
                const bool overlayControl=cetKey && (message == WM_CHAR ?
                    wp == (MapVirtualKeyW(cetKey,MAPVK_VK_TO_CHAR)&0xffff) :
                    wp == cetKey);
                if (wp != VK_OEM_COMMA && wp != L',' && !orientationControl && !overlayControl) {
                    int type = message == WM_CHAR ? 7 : ((message == WM_KEYDOWN || message == WM_SYSKEYDOWN) ? 5 : 6);
                    self->bridge->sendInput({type, 0, 0, static_cast<int>(wp), modifiers(), 0});
                }
                return 0;
            }
            if (message == WM_INPUT) {
                // CET 1.38.0 handles its overlay binding from raw keyboard
                // input. Preserve the configured single-key overlay shortcut
                // while the browser owns the remaining mouse/keyboard events.
                const UINT cetKey=self->cetOverlayKey.load(std::memory_order_relaxed);
                RAWINPUT raw{};
                UINT bytes=sizeof raw;
                if (cetKey && GetRawInputData(reinterpret_cast<HRAWINPUT>(lp), RID_INPUT,
                    &raw, &bytes, sizeof(RAWINPUTHEADER)) != static_cast<UINT>(-1) &&
                    raw.header.dwType == RIM_TYPEKEYBOARD && raw.data.keyboard.VKey == cetKey)
                    return CallWindowProcW(self->previous, hwnd, message, wp, lp);
                return DefWindowProcW(hwnd, message, wp, lp);
            }
            if (message == WM_SETCURSOR) { SetCursor(LoadCursorW(nullptr, IDC_ARROW)); return TRUE; }
        }
        return CallWindowProcW(self->previous, hwnd, message, wp, lp);
    }
};
