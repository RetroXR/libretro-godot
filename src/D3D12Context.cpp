#include "D3D12Context.hpp"

#ifdef _WIN32

#include "Debug.hpp"
#include "ReadbackMode.hpp"
#include "VideoTransferStats.hpp"

#include <windows.h>
#include <dxgi1_4.h>
#include <d3dcompiler.h>

#include <algorithm>
#include <cstring>

using namespace godot;

namespace Xenu
{
// All three are defined in D3D11Context.cpp; the conversion and the format
// tables are identical for both APIs.
void ConvertRowToRgba8(uint8_t* dst, const uint8_t* src, uint32_t pixels, bool bgra);
bool IsSupportedD3DFormat(DXGI_FORMAT format);
bool IsBgraD3DFormat(DXGI_FORMAT format);

namespace
{
template <typename T> void SafeRelease(T*& p)
{
    if (p)
    {
        p->Release();
        p = nullptr;
    }
}

} // namespace

void D3D12Context::s_SetTexture(void* handle, ID3D12Resource* texture, DXGI_FORMAT format)
{
    if (auto* self = static_cast<D3D12Context*>(handle))
    {
        self->SetTexture(texture, format);
    }
}

void D3D12Context::SetTexture(ID3D12Resource* texture, DXGI_FORMAT format)
{
    std::lock_guard<std::mutex> lock(m_state_mutex);
    m_current_texture = texture;
    m_current_format = format;
}

bool D3D12Context::Init(const uint8_t* adapter_luid)
{
    if (m_initialized)
    {
        return true;
    }

    // The GPU Godot draws on, so a frame can be shared with it.
    IDXGIAdapter1* adapter = nullptr;
    if (adapter_luid)
    {
        IDXGIFactory1* factory = nullptr;
        if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))))
        {
            for (UINT i = 0; factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; ++i)
            {
                DXGI_ADAPTER_DESC1 desc{};
                adapter->GetDesc1(&desc);
                if (std::memcmp(&desc.AdapterLuid, adapter_luid, sizeof(LUID)) == 0)
                {
                    char name[128] = {};
                    WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, name, sizeof(name) - 1, nullptr, nullptr);
                    Log(std::string("D3D12 device on Godot's GPU: ") + name);
                    break;
                }
                adapter->Release();
                adapter = nullptr;
            }
            factory->Release();
        }
        if (!adapter)
        {
            Log("D3D12: Godot's GPU is not a DXGI adapter here; using the default one (frames are not shared)");
        }
    }

    HRESULT hr =
        D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), reinterpret_cast<void**>(&m_device));
    if (adapter)
    {
        adapter->Release();
    }
    if (FAILED(hr))
    {
        LogError("D3D12CreateDevice failed: 0x" + std::to_string(static_cast<unsigned long>(hr)));
        return false;
    }

    D3D12_COMMAND_QUEUE_DESC queue_desc{};
    queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    queue_desc.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
    if (FAILED(m_device->CreateCommandQueue(&queue_desc, __uuidof(ID3D12CommandQueue),
                                            reinterpret_cast<void**>(&m_queue))))
    {
        LogError("D3D12 CreateCommandQueue failed.");
        Destroy();
        return false;
    }

    // One allocator per slot (an allocator may only be reset once the GPU is
    // done with what was recorded from it) and one list, reset onto whichever
    // allocator a refresh uses.
    bool allocated = true;
    for (Slot& slot : m_slots)
    {
        allocated = allocated && SUCCEEDED(m_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                                            __uuidof(ID3D12CommandAllocator),
                                                                            reinterpret_cast<void**>(&slot.alloc)));
    }
    if (!allocated ||
        FAILED(m_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, m_slots[0].alloc, nullptr,
                                           __uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void**>(&m_list))))
    {
        LogError("D3D12 command list creation failed.");
        Destroy();
        return false;
    }
    m_list->Close();

    if (FAILED(
            m_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&m_fence))))
    {
        LogError("D3D12 CreateFence failed.");
        Destroy();
        return false;
    }
    m_fence_event = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    if (!m_fence_event)
    {
        LogError("D3D12 CreateEvent failed.");
        Destroy();
        return false;
    }

    m_d3dcompiler = LoadLibraryA("d3dcompiler_47.dll");
    if (!m_d3dcompiler)
    {
        m_d3dcompiler = LoadLibraryA("d3dcompiler_46.dll");
    }
    pD3DCompile compile = nullptr;
    if (m_d3dcompiler)
    {
        compile = reinterpret_cast<pD3DCompile>(GetProcAddress(static_cast<HMODULE>(m_d3dcompiler), "D3DCompile"));
    }
    if (!compile)
    {
        LogError("Could not load D3DCompile from d3dcompiler_47.dll.");
        Destroy();
        return false;
    }

    m_interface.interface_type = RETRO_HW_RENDER_INTERFACE_D3D12;
    m_interface.interface_version = RETRO_HW_RENDER_INTERFACE_D3D12_VERSION;
    m_interface.handle = this;
    m_interface.device = m_device;
    m_interface.queue = m_queue;
    m_interface.D3DCompile = compile;
    m_interface.required_state = D3D12_RESOURCE_STATE_COPY_SOURCE;
    m_interface.set_texture = &D3D12Context::s_SetTexture;

    m_sync_readback = SyncReadbackForced();
    Log(m_sync_readback ? "D3D12 readback synchronous (XENU_SYNC_READBACK is set)"
                        : "D3D12 readback asynchronous: each frame shown one refresh late");
    m_initialized = true;
    LogOK("D3D12 device created.");
    return true;
}

void D3D12Context::Destroy()
{
    ReleaseRing();
    // A copy may still be in flight into a readback buffer (the async path
    // leaves one every refresh): let it land before releasing what it writes.
    if (m_fence && m_fence_event && m_fence_value > 0)
    {
        WaitFence(m_fence_value);
    }
    for (Slot& slot : m_slots)
    {
        SafeRelease(slot.readback);
        SafeRelease(slot.alloc);
        slot = Slot{};
    }
    m_next = 0;

    SafeRelease(m_list);
    SafeRelease(m_fence);
    if (m_fence_event)
    {
        CloseHandle(m_fence_event);
        m_fence_event = nullptr;
    }
    SafeRelease(m_queue);
    SafeRelease(m_device);

    if (m_d3dcompiler)
    {
        FreeLibrary(static_cast<HMODULE>(m_d3dcompiler));
        m_d3dcompiler = nullptr;
    }

    {
        std::lock_guard<std::mutex> lock(m_state_mutex);
        m_current_texture = nullptr;
        m_current_format = DXGI_FORMAT_UNKNOWN;
    }

    m_interface = {};
    m_initialized = false;
}

bool D3D12Context::EnsureReadbackBuffer(Slot& slot, uint64_t bytes)
{
    if (slot.readback && slot.readback_size >= bytes)
    {
        return true;
    }

    SafeRelease(slot.readback);
    slot.readback_size = 0;

    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;

    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = bytes;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_UNKNOWN;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    HRESULT hr =
        m_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                          __uuidof(ID3D12Resource), reinterpret_cast<void**>(&slot.readback));
    if (FAILED(hr))
    {
        LogError("D3D12 readback buffer creation failed: 0x" + std::to_string(static_cast<unsigned long>(hr)));
        return false;
    }

    slot.readback_size = bytes;
    return true;
}

bool D3D12Context::WaitFence(uint64_t value)
{
    if (m_fence->GetCompletedValue() >= value)
    {
        return true;
    }
    if (FAILED(m_fence->SetEventOnCompletion(value, m_fence_event)))
    {
        LogError("D3D12 readback: SetEventOnCompletion failed.");
        return false;
    }
    // Bounded: a copy is microseconds, and an INFINITE wait here froze the
    // emulation thread for good on a lost device.
    if (WaitForSingleObject(m_fence_event, 2000) != WAIT_OBJECT_0)
    {
        LogWarning("D3D12 readback: copy not finished after 2000 ms (fence " +
                   std::to_string(m_fence->GetCompletedValue()) + " of " + std::to_string(value) +
                   "); dropping the frame.");
        return false;
    }
    return true;
}

void D3D12Context::DropSlot(Slot& slot)
{
    slot.has_pixels = false;
    if (slot.ring_slot >= 0)
    {
        if (m_ring_ref && WaitFence(slot.fence_value))
        {
            m_ring_ref->Abandon(slot.ring_slot);
        }
        slot.ring_slot = -1;
    }
}

bool D3D12Context::CopyOut(Slot& slot, PackedByteArray& out, uint32_t& out_w, uint32_t& out_h,
                           VideoTransferStats* stats, int& out_slot)
{
    slot.has_pixels = false;
    if (slot.ring_slot >= 0)
    {
        const int ring_slot = slot.ring_slot;
        slot.ring_slot = -1;
        bool done;
        {
            VideoTransferTimer wait_timer(stats, VideoTransferStats::READBACK_WAIT);
            done = WaitFence(slot.fence_value);
        }
        if (!done)
        {
            return false; // the slot stays busy: the copy may still be writing it
        }
        out_slot = ring_slot;
        out_w = slot.width;
        out_h = slot.height;
        return true;
    }
    if (!slot.readback || slot.width == 0 || slot.height == 0)
    {
        return false;
    }
    {
        // For the previous refresh's copy, normally already done.
        VideoTransferTimer wait_timer(stats, VideoTransferStats::READBACK_WAIT);
        if (!WaitFence(slot.fence_value))
        {
            return false;
        }
    }

    VideoTransferTimer copy_timer(stats, VideoTransferStats::READBACK_COPY);
    void* mapped = nullptr;
    D3D12_RANGE read_range{0, static_cast<SIZE_T>(slot.total_bytes)};
    if (FAILED(slot.readback->Map(0, &read_range, &mapped)) || !mapped)
    {
        LogError("D3D12 readback: Map failed.");
        return false;
    }

    const uint32_t width = slot.width;
    const uint32_t height = slot.height;
    out.resize(static_cast<int64_t>(width) * height * 4);
    const uint32_t copy_w = std::min<uint32_t>(width, slot.tex_width);
    const uint32_t copy_h = std::min<uint32_t>(height, slot.num_rows);
    const bool bgra = IsBgraD3DFormat(slot.format);

    uint8_t* dst_base = out.ptrw();
    if (copy_w < width || copy_h < height)
    {
        std::memset(dst_base, 0, static_cast<size_t>(width) * height * 4);
    }
    const uint8_t* src_base = static_cast<const uint8_t*>(mapped) + slot.footprint.Offset;
    for (uint32_t y = 0; y < copy_h; ++y)
    {
        ConvertRowToRgba8(dst_base + static_cast<size_t>(y) * width * 4,
                          src_base + static_cast<size_t>(y) * slot.footprint.Footprint.RowPitch, copy_w, bgra);
    }

    D3D12_RANGE written{0, 0};
    slot.readback->Unmap(0, &written);
    out_w = width;
    out_h = height;
    return true;
}

bool D3D12Context::TakePending(PackedByteArray& out, uint32_t& out_w, uint32_t& out_h, VideoTransferStats* stats,
                               int& out_slot)
{
    out_slot = -1;
    for (Slot& slot : m_slots)
    {
        if (slot.has_pixels)
        {
            return CopyOut(slot, out, out_w, out_h, stats, out_slot);
        }
    }
    return false;
}

void D3D12Context::Discard()
{
    for (Slot& slot : m_slots)
    {
        DropSlot(slot);
    }
}

bool D3D12Context::CreateSharedSlots(uint32_t width, uint32_t height, bool bgra,
                                     std::array<void*, SharedFrameRing::kSlots>& handles)
{
    ReleaseRing();
    handles.fill(nullptr);
    for (int i = 0; i < SharedFrameRing::kSlots; ++i)
    {
        // TYPELESS so Godot can view it as UNORM and sRGB; a shared committed
        // resource, which VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT imports.
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = width;
        desc.Height = height;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = bgra ? DXGI_FORMAT_B8G8R8A8_TYPELESS : DXGI_FORMAT_R8G8B8A8_TYPELESS;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        HRESULT hr = m_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_SHARED, &desc,
                                                       D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource),
                                                       reinterpret_cast<void**>(&m_shared[i]));
        HANDLE handle = nullptr;
        if (SUCCEEDED(hr))
        {
            hr = m_device->CreateSharedHandle(m_shared[i], nullptr, GENERIC_ALL, nullptr, &handle);
        }
        if (FAILED(hr) || !handle)
        {
            LogWarning("D3D12: could not make shared slot " + std::to_string(i) + " (0x" +
                       std::to_string(static_cast<unsigned long>(hr)) + ")");
            for (void*& h : handles)
            {
                if (h)
                {
                    CloseHandle(h), h = nullptr;
                }
            }
            ReleaseRing();
            return false;
        }
        handles[i] = handle;
    }
    m_shared_width = width;
    m_shared_height = height;
    m_shared_bgra = bgra;
    return true;
}

void D3D12Context::ActivateRing(const std::shared_ptr<SharedFrameRing>& ring, uint32_t generation)
{
    m_ring_ref = ring;
    m_ring_generation = generation;
    Log("D3D12: shared ring " + std::to_string(generation) + " (" + std::to_string(m_shared_width) + "x" +
        std::to_string(m_shared_height) + "): frames are copied on the GPU into Godot's textures, no host copy");
}

void D3D12Context::ReleaseRing()
{
    for (Slot& slot : m_slots)
    {
        DropSlot(slot);
    }
    if (m_fence && m_fence_event && m_fence_value > 0)
    {
        WaitFence(m_fence_value); // nothing still copies into a shared slot
    }
    for (ID3D12Resource*& r : m_shared)
    {
        SafeRelease(r);
    }
    if (m_ring_generation)
    {
        Log("D3D12: shared ring " + std::to_string(m_ring_generation) + " released");
    }
    m_ring_ref.reset();
    m_ring_generation = 0;
    m_shared_width = m_shared_height = 0;
    m_shared_bgra = false;
}

bool D3D12Context::ReadbackToPixels(uint32_t width, uint32_t height, PackedByteArray& out, uint32_t& out_w,
                                    uint32_t& out_h, VideoTransferStats* stats, int& out_slot)
{
    out_slot = -1;
    VideoTransferTimer total_timer(stats, VideoTransferStats::READBACK_TOTAL);
    if (!m_initialized || width == 0 || height == 0)
    {
        return false;
    }

    ID3D12Resource* texture = nullptr;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    {
        std::lock_guard<std::mutex> lock(m_state_mutex);
        texture = m_current_texture;
        format = m_current_format;
    }

    if (!texture)
    {
        if (!m_warned_no_texture)
        {
            m_warned_no_texture = true;
            LogWarning("D3D12 readback: the core has not called set_texture yet.");
        }
        return TakePending(out, out_w, out_h, stats, out_slot);
    }

    const D3D12_RESOURCE_DESC tex_desc = texture->GetDesc();
    if (format == DXGI_FORMAT_UNKNOWN)
    {
        format = tex_desc.Format;
    }

    if (!IsSupportedD3DFormat(format))
    {
        if (!m_warned_format)
        {
            m_warned_format = true;
            LogError("D3D12 readback: unsupported texture format " + std::to_string(format));
        }
        return TakePending(out, out_w, out_h, stats, out_slot);
    }

    Slot& current = m_slots[m_next];
    Slot& previous = m_slots[m_next ^ 1];

    // This slot's allocator and buffer were last used two refreshes ago, and
    // that copy was waited for when it was shown: normally free already.
    {
        VideoTransferTimer wait_timer(stats, VideoTransferStats::READBACK_WAIT);
        if (!WaitFence(current.fence_value))
        {
            return TakePending(out, out_w, out_h, stats, out_slot);
        }
    }

    DropSlot(current); // collected or dropped a refresh ago; never pending here

    // Into the shared ring when it fits: the R8G8B8A8 family copies into its
    // TYPELESS slots unchanged; anything else keeps the host path.
    int ring_target = -1;
    const bool is_rgba = format == DXGI_FORMAT_R8G8B8A8_UNORM || format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
                         format == DXGI_FORMAT_R8G8B8A8_TYPELESS;
    const bool is_bgra = format == DXGI_FORMAT_B8G8R8A8_UNORM || format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
                         format == DXGI_FORMAT_B8G8R8A8_TYPELESS;
    m_frame_family = is_rgba ? 0 : is_bgra ? 1 : 2;
    // Copied unchanged only into slots of its own family (the ring is made to
    // match: VideoHandler::SharedRingForD3D reads FrameFamily()).
    const bool rgba = m_shared_bgra ? is_bgra : is_rgba;
    if (m_ring_ref && m_ring_generation != 0 && width == m_shared_width && height == m_shared_height &&
        width <= tex_desc.Width && height <= tex_desc.Height)
    {
        if (!rgba && !m_warned_ring_format)
        {
            m_warned_ring_format = true;
            Log("D3D12: DXGI format " + std::to_string(format) +
                " is read back through host memory: it cannot be copied into the shared ring unchanged");
        }
        if (rgba)
        {
            ring_target = m_ring_ref->AcquireFree();
            if (ring_target < 0)
            {
                // Every slot still in use: not published; the previous one still is.
                m_next ^= 1;
                return previous.has_pixels && CopyOut(previous, out, out_w, out_h, stats, out_slot);
            }
        }
    }

    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT num_rows = 0;
    UINT64 row_size = 0;
    UINT64 total_bytes = 0;
    m_device->GetCopyableFootprints(&tex_desc, 0, 1, 0, &footprint, &num_rows, &row_size, &total_bytes);

    if (ring_target < 0 && !EnsureReadbackBuffer(current, total_bytes))
    {
        return TakePending(out, out_w, out_h, stats, out_slot);
    }

    if (FAILED(current.alloc->Reset()) || FAILED(m_list->Reset(current.alloc, nullptr)))
    {
        LogError("D3D12 readback: command list reset failed.");
        if (ring_target >= 0)
        {
            m_ring_ref->Abandon(ring_target);
        }
        return TakePending(out, out_w, out_h, stats, out_slot);
    }

    // No barrier: required_state is COPY_SOURCE, so the core already left it
    // in the state this copy needs. The core's own transition out of it before
    // it next draws into the texture is what orders that draw after this copy
    // on the queue, so nothing has to wait for the copy here.
    D3D12_TEXTURE_COPY_LOCATION src{};
    src.pResource = texture;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = 0;

    if (ring_target >= 0)
    {
        ID3D12Resource* shared = m_shared[ring_target];
        D3D12_RESOURCE_BARRIER to_dst{};
        to_dst.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        to_dst.Transition.pResource = shared;
        to_dst.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        to_dst.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
        to_dst.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
        m_list->ResourceBarrier(1, &to_dst);

        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = shared;
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst.SubresourceIndex = 0;
        D3D12_BOX box{0, 0, 0, width, height, 1};
        m_list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);

        // Back to COMMON, the state another API (Godot's Vulkan) may read in.
        D3D12_RESOURCE_BARRIER to_common = to_dst;
        to_common.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        to_common.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
        m_list->ResourceBarrier(1, &to_common);
    }
    else
    {
        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = current.readback;
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint = footprint;
        m_list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }
    m_list->Close();

    ID3D12CommandList* lists[] = {m_list};
    m_queue->ExecuteCommandLists(1, lists);

    const uint64_t target = ++m_fence_value;
    if (FAILED(m_queue->Signal(m_fence, target)))
    {
        LogError("D3D12 readback: fence signal failed.");
        if (ring_target >= 0)
        {
            m_ring_ref->Abandon(ring_target);
        }
        return TakePending(out, out_w, out_h, stats, out_slot);
    }

    current.ring_slot = ring_target;
    current.fence_value = target;
    current.has_pixels = true;
    current.width = width;
    current.height = height;
    current.tex_width = static_cast<uint32_t>(tex_desc.Width);
    current.num_rows = num_rows;
    current.format = format;
    current.footprint = footprint;
    current.total_bytes = total_bytes;
    m_next ^= 1;

    if (m_sync_readback)
    {
        DropSlot(previous);
        return CopyOut(current, out, out_w, out_h, stats, out_slot);
    }
    return previous.has_pixels && CopyOut(previous, out, out_w, out_h, stats, out_slot);
}

} // namespace Xenu

#endif // _WIN32
