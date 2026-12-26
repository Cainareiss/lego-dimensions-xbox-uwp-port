/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <atomic>

#include <rex/logging.h>
#include <rex/math.h>
#include <rex/ui/d3d12/d3d12_upload_buffer_pool.h>
#include <rex/ui/d3d12/d3d12_util.h>

namespace rex::ui::d3d12 {

// Align to D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT not to waste any space if
// it's smaller (the size of the heap backing the buffer will be aligned to
// D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT anyway).
D3D12UploadBufferPool::D3D12UploadBufferPool(const D3D12Provider& provider, size_t page_size)
    : GraphicsUploadBufferPool(
          rex::align(page_size, size_t(D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT))),
      provider_(provider) {}

uint8_t* D3D12UploadBufferPool::Request(uint64_t submission_index, size_t size, size_t alignment,
                                        ID3D12Resource** buffer_out, size_t* offset_out,
                                        D3D12_GPU_VIRTUAL_ADDRESS* gpu_address_out) {
  size_t offset;
  const D3D12Page* page = static_cast<const D3D12Page*>(
      GraphicsUploadBufferPool::Request(submission_index, size, alignment, offset));
  if (!page) {
    return nullptr;
  }
  if (buffer_out) {
    *buffer_out = page->buffer_.Get();
  }
  if (offset_out) {
    *offset_out = offset;
  }
  if (gpu_address_out) {
    *gpu_address_out = page->gpu_address_ + offset;
  }
  return reinterpret_cast<uint8_t*>(page->mapping_) + offset;
}

uint8_t* D3D12UploadBufferPool::RequestPartial(uint64_t submission_index, size_t size,
                                               size_t alignment, ID3D12Resource** buffer_out,
                                               size_t* offset_out, size_t* size_out,
                                               D3D12_GPU_VIRTUAL_ADDRESS* gpu_address_out) {
  size_t offset, size_obtained;
  const D3D12Page* page = static_cast<const D3D12Page*>(GraphicsUploadBufferPool::RequestPartial(
      submission_index, size, alignment, offset, size_obtained));
  if (!page) {
    return nullptr;
  }
  if (buffer_out) {
    *buffer_out = page->buffer_.Get();
  }
  if (offset_out) {
    *offset_out = offset;
  }
  if (size_out) {
    *size_out = size_obtained;
  }
  if (gpu_address_out) {
    *gpu_address_out = page->gpu_address_ + offset;
  }
  return reinterpret_cast<uint8_t*>(page->mapping_) + offset;
}

GraphicsUploadBufferPool::Page* D3D12UploadBufferPool::CreatePageImplementation() {
#if defined(REXGLUE_XBOX_UWP)
  static std::atomic<uint32_t> xbox_startup_upload_page_count{0};
  uint32_t xbox_startup_upload_page_index =
      xbox_startup_upload_page_count.load(std::memory_order_relaxed);
  if (xbox_startup_upload_page_index < 16) {
    xbox_startup_upload_page_index =
        xbox_startup_upload_page_count.fetch_add(1, std::memory_order_relaxed);
  }
  const bool xbox_trace_upload_page = xbox_startup_upload_page_index < 16;
#endif
  D3D12_RESOURCE_DESC buffer_desc;
  util::FillBufferResourceDesc(buffer_desc, page_size_, D3D12_RESOURCE_FLAG_NONE);
  Microsoft::WRL::ComPtr<ID3D12Resource> buffer;
#if defined(REXGLUE_XBOX_UWP)
  if (xbox_trace_upload_page) {
    REXLOG_INFO("Xbox upload page {}: before CreateCommittedResource bytes={} heap_flags={:08X}",
                xbox_startup_upload_page_index, page_size_,
                uint32_t(provider_.GetHeapFlagCreateNotZeroed()));
    rex::FlushLogging();
  }
#endif
  const HRESULT create_result = provider_.GetDevice()->CreateCommittedResource(
      &util::kHeapPropertiesUpload, provider_.GetHeapFlagCreateNotZeroed(), &buffer_desc,
      D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&buffer));
#if defined(REXGLUE_XBOX_UWP)
  if (xbox_trace_upload_page) {
    REXLOG_INFO("Xbox upload page {}: after CreateCommittedResource HRESULT=0x{:08X} resource={}",
                xbox_startup_upload_page_index, uint32_t(create_result),
                static_cast<void*>(buffer.Get()));
    rex::FlushLogging();
  }
#endif
  if (FAILED(create_result)) {
    REXLOG_ERROR("Failed to create a D3D upload buffer with {} bytes: HRESULT 0x{:08X}",
                 page_size_, uint32_t(create_result));
    return nullptr;
  }
  D3D12_RANGE read_range;
  read_range.Begin = 0;
  read_range.End = 0;
  void* mapping;
#if defined(REXGLUE_XBOX_UWP)
  if (xbox_trace_upload_page) {
    REXLOG_INFO("Xbox upload page {}: before Map resource={}",
                xbox_startup_upload_page_index, static_cast<void*>(buffer.Get()));
    rex::FlushLogging();
  }
#endif
  const HRESULT map_result = buffer->Map(0, &read_range, &mapping);
#if defined(REXGLUE_XBOX_UWP)
  if (xbox_trace_upload_page) {
    REXLOG_INFO("Xbox upload page {}: after Map HRESULT=0x{:08X}",
                xbox_startup_upload_page_index, uint32_t(map_result));
    rex::FlushLogging();
  }
#endif
  if (FAILED(map_result)) {
    REXLOG_ERROR("Failed to map a D3D upload buffer with {} bytes: HRESULT 0x{:08X}",
                 page_size_, uint32_t(map_result));
    // The ComPtr owns the only reference here; its destructor releases it.
    return nullptr;
  }
#if defined(REXGLUE_XBOX_UWP)
  if (xbox_trace_upload_page) {
    REXLOG_INFO("Xbox upload page {}: before GetGPUVirtualAddress resource={}",
                xbox_startup_upload_page_index, static_cast<void*>(buffer.Get()));
    rex::FlushLogging();
  }
#endif
  const D3D12_GPU_VIRTUAL_ADDRESS gpu_address = buffer->GetGPUVirtualAddress();
#if defined(REXGLUE_XBOX_UWP)
  if (xbox_trace_upload_page) {
    REXLOG_INFO("Xbox upload page {}: after GetGPUVirtualAddress address={:016X}",
                xbox_startup_upload_page_index, gpu_address);
    rex::FlushLogging();
  }
#endif
  // Unmapping will be done implicitly when the resource is destroyed.
  return new D3D12Page(buffer.Get(), mapping, gpu_address);
}

D3D12UploadBufferPool::D3D12Page::D3D12Page(ID3D12Resource* buffer, void* mapping,
                                         D3D12_GPU_VIRTUAL_ADDRESS gpu_address)
    : buffer_(buffer), mapping_(mapping), gpu_address_(gpu_address) {}

}  // namespace rex::ui::d3d12
