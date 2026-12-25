#pragma once
#include <windows.h>
#include <d3d12.h>
#include <atomic>
#include <utility>

// Home menu offsets verified against the exact 1.5.9 executable hash.
class BrowserHomeTile {
public:
    void initialize(unsigned char* module) { phone = module; }
    bool isHome() const {
        return phone && phone[0x9F532] == 1 && *reinterpret_cast<const int*>(phone + 0x993E4) == 0;
    }
    bool selected() const { return chosen.load(); }
    bool takeRequest() { return openRequested.exchange(false); }
    void noteBrowserOpen(bool open) {
        if (open && phone && *reinterpret_cast<const int*>(phone + 0x993E4) == 1 && phone[0x993F8]) browserOpen.store(true);
        if (!phone || !phone[0x9F532]) { browserOpen.store(false); setSelected(false); }
    }
    void shutdown() { setSelected(false); }
    SHORT filter(int key, SHORT state) {
        if (browserOpen.load() && phone && phone[0x9F532] &&
            *reinterpret_cast<const int*>(phone + 0x993E4) == 1 && !phone[0x993F8]) {
            // The original Back action has already run its message-thread cleanup.
            // Returning to mode zero uses the same home state as the native app back action.
            *reinterpret_cast<int*>(phone + 0x993E4) = 0;
            browserOpen.store(false);
            setSelected(true);
        }
        if (key != VK_DOWN && key != VK_UP && key != VK_RETURN && key != VK_BACK && key != VK_LEFT && key != VK_RIGHT &&
            key != VK_ESCAPE && key != 'Q' && key != 'E' && key != 'F' && key != 'R') return state;
        const bool down = (state & 0x8000) != 0;
        const bool rising = down && !pressed[key];
        pressed[key] = down;
        if (!down) blocked[key] = false;
        if (!isHome()) setSelected(false);
        else if (rising && !blocked[key]) {
            auto& selection = *reinterpret_cast<int*>(phone + 0x993E8);
            if (chosen.load()) {
                if (key == VK_RETURN || key == 'F') { openRequested.store(true); setSelected(false); }
                else if (key == 'Q') { selection = 5; setSelected(false); }
                else if (key == 'E') { selection = 0; setSelected(false); }
                else if (key == VK_UP || key == VK_BACK || key == 'R' || key == VK_ESCAPE) setSelected(false);
                blocked[key] = true;
            } else if ((key == VK_DOWN && selection >= 3) || (key == 'E' && selection == 5) || (key == 'Q' && selection == 0)) {
                setSelected(true);
                blocked[key] = true;
            }
        }
        return blocked[key] ? 0 : state;
    }
    bool create(ID3D12Device* device) {
        D3D12_HEAP_PROPERTIES heap{}; heap.Type = D3D12_HEAP_TYPE_UPLOAD; heap.CreationNodeMask = heap.VisibleNodeMask = 1;
        D3D12_RESOURCE_DESC desc{}; desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; desc.Width = variantBytes * 2;
        desc.Height = 1; desc.DepthOrArraySize = 1; desc.MipLevels = 1; desc.SampleDesc.Count = 1; desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
            __uuidof(ID3D12Resource), reinterpret_cast<void**>(&upload)))) return false;
        unsigned char* dest = nullptr; D3D12_RANGE range{0,0};
        if (FAILED(upload->Map(0, &range, reinterpret_cast<void**>(&dest)))) return false;
        bool success = paint(dest, false) && paint(dest + variantBytes, true);
        upload->Unmap(0, nullptr);
        if (!success) { upload->Release(); upload = nullptr; }
        return success;
    }
    void render(ID3D12GraphicsCommandList* list, ID3D12Resource* target, bool fresh) {
        if (!upload || !target || !isHome()) { drawnTarget = nullptr; return; }
        const bool highlight = chosen.load();
        if (!fresh && drawnTarget == target && highlight == drawnSelected) return;
        const auto desc = target->GetDesc();
        if (desc.Width != 1024 || desc.Height != 1976 || desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM) return;
        D3D12_RESOURCE_BARRIER transition{}; transition.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        transition.Transition = {target, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST};
        list->ResourceBarrier(1, &transition);
        D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
        src.pResource = upload; src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint.Offset = highlight ? variantBytes : 0;
        src.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, width, height, 1, pitch};
        dst.pResource = target; dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        list->CopyTextureRegion(&dst, 64, 1976 - 1712, 0, &src, nullptr);
        std::swap(transition.Transition.StateBefore, transition.Transition.StateAfter);
        list->ResourceBarrier(1, &transition);
        drawnTarget = target; drawnSelected = highlight;
    }
private:
    static constexpr UINT width = 280, height = 372, pitch = 1280;
    static constexpr UINT64 variantBytes = (UINT64(pitch) * height + 511) & ~511ull;
    unsigned char* phone = nullptr;
    ID3D12Resource* upload = nullptr;
    ID3D12Resource* drawnTarget = nullptr;
    bool drawnSelected = false;
    std::atomic<bool> chosen{false}, openRequested{false}, browserOpen{false};
    // Only the home renderer's verified short JNE over the selected border is
    // changed. Both instructions have the same length; no original file is edited.
    void setSelected(bool selected) {
        if (chosen.exchange(selected) == selected || !phone) return;
        auto* branch = phone + 0x503C2;
        const unsigned char expected = selected ? 0x75 : 0xEB;
        if (branch[0] != expected || branch[1] != 0x4D) return;
        DWORD protect = 0;
        if (!VirtualProtect(branch, 1, PAGE_EXECUTE_READWRITE, &protect)) return;
        *reinterpret_cast<volatile unsigned char*>(branch) = selected ? 0xEB : 0x75;
        FlushInstructionCache(GetCurrentProcess(), branch, 1);
        DWORD ignored = 0; VirtualProtect(branch, 1, protect, &ignored);
    }
    bool pressed[256]{}, blocked[256]{};
    static bool paint(unsigned char* out, bool highlight) {
        BITMAPINFO bitmap{}; bitmap.bmiHeader.biSize = sizeof(BITMAPINFOHEADER); bitmap.bmiHeader.biWidth = width;
        bitmap.bmiHeader.biHeight = -static_cast<LONG>(height); bitmap.bmiHeader.biPlanes = 1; bitmap.bmiHeader.biBitCount = 32;
        HDC dc = CreateCompatibleDC(nullptr); void* pixels = nullptr;
        HBITMAP dib = CreateDIBSection(dc, &bitmap, DIB_RGB_COLORS, &pixels, nullptr, 0);
        if (!dc || !dib || !pixels) { if (dib) DeleteObject(dib); if (dc) DeleteDC(dc); return false; }
        auto old = SelectObject(dc, dib);
        RECT full{0,0,width,height}; HBRUSH bg = CreateSolidBrush(RGB(9,35,44)); FillRect(dc, &full, bg); DeleteObject(bg);
        const COLORREF cyan = RGB(67,211,235);
        if (highlight) {
            HPEN yellow = CreatePen(PS_SOLID, 5, RGB(255,211,94));
            auto prevPen = SelectObject(dc, yellow); auto prevBrush = SelectObject(dc, GetStockObject(NULL_BRUSH));
            POINT corners[]{{8,8},{width-8,8},{width-8,height-40},{width-30,height-12},{8,height-12},{8,8}};
            Polyline(dc, corners, static_cast<int>(std::size(corners)));
            SelectObject(dc, prevPen); SelectObject(dc, prevBrush); DeleteObject(yellow);
        }
        HPEN outline = CreatePen(PS_SOLID, highlight ? 8 : 4, cyan);
        auto oldPen = SelectObject(dc, outline); auto oldBrush = SelectObject(dc, GetStockObject(NULL_BRUSH));
        Ellipse(dc, 16, 12, 264, 260);
        Ellipse(dc, 64, 60, 216, 212); Ellipse(dc, 105, 60, 175, 212);
        MoveToEx(dc, 65,136,nullptr); LineTo(dc,215,136);
        MoveToEx(dc, 77,98,nullptr); LineTo(dc,203,98);
        MoveToEx(dc, 77,174,nullptr); LineTo(dc,203,174);
        SelectObject(dc, oldPen); SelectObject(dc, oldBrush); DeleteObject(outline);
        HFONT font = CreateFontW(42,0,0,0,FW_SEMIBOLD,FALSE,FALSE,FALSE,DEFAULT_CHARSET,OUT_DEFAULT_PRECIS,CLIP_DEFAULT_PRECIS,ANTIALIASED_QUALITY,DEFAULT_PITCH,L"Segoe UI");
        auto oldFont = SelectObject(dc, font); SetBkMode(dc, TRANSPARENT); SetTextColor(dc, cyan);
        RECT label{0,278,width,height}; DrawTextW(dc,L"Browser",-1,&label,DT_CENTER|DT_SINGLELINE|DT_TOP);
        GdiFlush();
        auto* input = static_cast<const unsigned char*>(pixels);
        for (UINT y = 0; y < height; ++y) for (UINT x = 0; x < width; ++x) {
            const auto* p = input + ((height - 1 - y)*width + x)*4; auto* d = out + y*pitch + x*4;
            d[0]=p[2]; d[1]=p[1]; d[2]=p[0]; d[3]=255;
        }
        SelectObject(dc, oldFont); DeleteObject(font); SelectObject(dc, old); DeleteObject(dib); DeleteDC(dc);
        return true;
    }
};
