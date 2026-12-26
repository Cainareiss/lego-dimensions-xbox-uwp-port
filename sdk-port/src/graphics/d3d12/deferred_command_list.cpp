/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2019 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <algorithm>
#include <atomic>

#include <rex/assert.h>
#include <rex/dbg.h>
#include <rex/graphics/d3d12/command_processor.h>
#include <rex/graphics/d3d12/deferred_command_list.h>
#include <rex/graphics/flags.h>
#include <rex/logging.h>
#include <rex/math.h>

namespace rex::graphics::d3d12 {

namespace {
// Written by the command processor thread in Execute; read after a device loss.
D3D12_GPU_VIRTUAL_ADDRESS g_breadcrumb_address = 0;
const volatile uint32_t* g_breadcrumb_cpu = nullptr;
constexpr uint32_t kBreadcrumbOpCount = 8192;
GpuBreadcrumbOp g_breadcrumb_ops[kBreadcrumbOpCount];
std::atomic<uint32_t> g_breadcrumb_sequence{0};
}  // namespace

void SetGpuBreadcrumbTarget(D3D12_GPU_VIRTUAL_ADDRESS address, const volatile uint32_t* cpu) {
  g_breadcrumb_cpu = cpu;
  g_breadcrumb_address = address;
}

bool ReadGpuBreadcrumbs(uint32_t& started, uint32_t& finished) {
  if (!g_breadcrumb_cpu) {
    return false;
  }
  started = g_breadcrumb_cpu[0];
  finished = g_breadcrumb_cpu[1];
  return true;
}

bool GetGpuBreadcrumbOp(uint32_t sequence, GpuBreadcrumbOp& op) {
  const uint32_t last = g_breadcrumb_sequence.load(std::memory_order_acquire);
  if (!sequence || sequence > last || last - sequence >= kBreadcrumbOpCount) {
    return false;
  }
  op = g_breadcrumb_ops[sequence % kBreadcrumbOpCount];
  return op.sequence == sequence;
}

const char* GpuBreadcrumbCommandName(uint32_t command) {
  switch (command) {
    case 3: return "CopyBufferRegion";
    case 4: return "CopyResource";
    case 5: return "CopyTexture";
    case 6: return "CopyTextureRegion";
    case 7: return "Dispatch";
    case 8: return "DrawIndexed";
    case 9: return "Draw";
    default: return "?";
  }
}

DeferredCommandList::DeferredCommandList(const D3D12CommandProcessor& command_processor,
                                         size_t initial_size)
    : command_processor_(command_processor) {
  command_stream_.reserve(initial_size / sizeof(uintmax_t));
}

void DeferredCommandList::Reset() {
  command_stream_.clear();
}

void DeferredCommandList::Execute(ID3D12GraphicsCommandList* command_list,
                                  ID3D12GraphicsCommandList1* command_list_1) {
#if XE_GPU_FINE_GRAINED_DRAW_SCOPES
  SCOPE_profile_cpu_f("gpu");
#endif  // XE_GPU_FINE_GRAINED_DRAW_SCOPES
  const uintmax_t* stream = command_stream_.data();
  size_t stream_remaining = command_stream_.size();
  ID3D12PipelineState* current_pipeline_state = nullptr;
  static_assert(uint32_t(Command::kD3DCopyBufferRegion) == 3 &&
                uint32_t(Command::kD3DDispatch) == 7 && uint32_t(Command::kD3DDrawInstanced) == 9,
                "GpuBreadcrumbCommandName numbering");
  ID3D12GraphicsCommandList2* breadcrumb_list = nullptr;
  const D3D12_GPU_VIRTUAL_ADDRESS breadcrumb_address = g_breadcrumb_address;
  if (breadcrumb_address &&
      FAILED(command_list->QueryInterface(IID_PPV_ARGS(&breadcrumb_list)))) {
    breadcrumb_list = nullptr;
  }
  uint32_t draw_tag = 0;
  uint32_t breadcrumb_sequence = 0;
  const auto breadcrumb_begin = [&](Command command, uint32_t a0, uint32_t a1, uint32_t a2) {
    if (!breadcrumb_list) {
      return;
    }
    breadcrumb_sequence = g_breadcrumb_sequence.load(std::memory_order_relaxed) + 1;
    GpuBreadcrumbOp& op = g_breadcrumb_ops[breadcrumb_sequence % kBreadcrumbOpCount];
    op.sequence = breadcrumb_sequence;
    op.command = uint32_t(command);
    op.draw_tag = draw_tag;
    op.args[0] = a0;
    op.args[1] = a1;
    op.args[2] = a2;
    op.pipeline = current_pipeline_state;
    g_breadcrumb_sequence.store(breadcrumb_sequence, std::memory_order_release);
    const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER parameter = {breadcrumb_address,
                                                            breadcrumb_sequence};
    const D3D12_WRITEBUFFERIMMEDIATE_MODE mode = D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_IN;
    breadcrumb_list->WriteBufferImmediate(1, &parameter, &mode);
  };
  const auto breadcrumb_end = [&]() {
    draw_tag = 0;
    if (!breadcrumb_list) {
      return;
    }
    const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER parameter = {breadcrumb_address + 4,
                                                            breadcrumb_sequence};
    const D3D12_WRITEBUFFERIMMEDIATE_MODE mode = D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_OUT;
    breadcrumb_list->WriteBufferImmediate(1, &parameter, &mode);
  };
#if defined(REXGLUE_XBOX_UWP)
  static std::atomic<uint32_t> xbox_startup_replay_count{0};
  uint32_t xbox_startup_replay_index = xbox_startup_replay_count.load(std::memory_order_relaxed);
  if (xbox_startup_replay_index < 2) {
    xbox_startup_replay_index = xbox_startup_replay_count.fetch_add(1, std::memory_order_relaxed);
  }
  const bool xbox_trace_replay = xbox_startup_replay_index < 2;
  uint32_t xbox_command_index = 0;
  if (xbox_trace_replay) {
    REXGPU_INFO("Xbox D3D12 replay {}: begin stream_elements={}",
                xbox_startup_replay_index, stream_remaining);
    rex::FlushLogging();
  }
#endif
  while (stream_remaining != 0) {
    const CommandHeader& header = *reinterpret_cast<const CommandHeader*>(stream);
    stream += kCommandHeaderSizeElements;
    stream_remaining -= kCommandHeaderSizeElements;
#if defined(REXGLUE_XBOX_UWP)
    const bool xbox_trace_command = xbox_trace_replay && xbox_command_index < 256;
    if (xbox_trace_command) {
      REXGPU_INFO("Xbox D3D12 replay {} command {} enum={}: before",
                  xbox_startup_replay_index, xbox_command_index, uint32_t(header.command));
      rex::FlushLogging();
    }
#endif
    switch (header.command) {
      case Command::kD3DClearDepthStencilView: {
        auto& args = *reinterpret_cast<const ClearDepthStencilViewHeader*>(stream);
        command_list->ClearDepthStencilView(
            args.depth_stencil_view, args.clear_flags, args.depth, args.stencil, args.num_rects,
            args.num_rects ? reinterpret_cast<const D3D12_RECT*>(&args + 1) : nullptr);
      } break;
      case Command::kD3DClearRenderTargetView: {
        auto& args = *reinterpret_cast<const ClearRenderTargetViewHeader*>(stream);
        command_list->ClearRenderTargetView(
            args.render_target_view, args.color_rgba, args.num_rects,
            args.num_rects ? reinterpret_cast<const D3D12_RECT*>(&args + 1) : nullptr);
      } break;
      case Command::kD3DClearUnorderedAccessViewUint: {
        auto& args = *reinterpret_cast<const ClearUnorderedAccessViewHeader*>(stream);
        command_list->ClearUnorderedAccessViewUint(
            args.view_gpu_handle_in_current_heap, args.view_cpu_handle, args.resource,
            args.values_uint, args.num_rects,
            args.num_rects ? reinterpret_cast<const D3D12_RECT*>(&args + 1) : nullptr);
      } break;
      case Command::kD3DCopyBufferRegion: {
        auto& args = *reinterpret_cast<const D3DCopyBufferRegionArguments*>(stream);
        breadcrumb_begin(header.command, uint32_t(args.num_bytes), uint32_t(args.src_offset),
                         uint32_t(args.dst_offset));
        command_list->CopyBufferRegion(args.dst_buffer, args.dst_offset, args.src_buffer,
                                       args.src_offset, args.num_bytes);
        breadcrumb_end();
      } break;
      case Command::kD3DCopyResource: {
        auto& args = *reinterpret_cast<const D3DCopyResourceArguments*>(stream);
        breadcrumb_begin(header.command, 0, 0, 0);
        command_list->CopyResource(args.dst_resource, args.src_resource);
        breadcrumb_end();
      } break;
      case Command::kCopyTexture: {
        auto& args = *reinterpret_cast<const CopyTextureArguments*>(stream);
        breadcrumb_begin(header.command, 0, 0, 0);
        command_list->CopyTextureRegion(&args.dst, 0, 0, 0, &args.src, nullptr);
        breadcrumb_end();
      } break;
      case Command::kD3DCopyTextureRegion: {
        auto& args = *reinterpret_cast<const D3DCopyTextureRegionArguments*>(stream);
        breadcrumb_begin(header.command, args.dst_x, args.dst_y, args.dst_z);
        command_list->CopyTextureRegion(&args.dst, args.dst_x, args.dst_y, args.dst_z, &args.src,
                                        args.has_src_box ? &args.src_box : nullptr);
        breadcrumb_end();
      } break;
      case Command::kD3DDispatch: {
        if (current_pipeline_state != nullptr) {
          auto& args = *reinterpret_cast<const D3DDispatchArguments*>(stream);
          breadcrumb_begin(header.command, args.thread_group_count_x, args.thread_group_count_y,
                           args.thread_group_count_z);
          command_list->Dispatch(args.thread_group_count_x, args.thread_group_count_y,
                                 args.thread_group_count_z);
          breadcrumb_end();
        }
        draw_tag = 0;
      } break;
      case Command::kD3DDrawIndexedInstanced: {
        if (current_pipeline_state != nullptr) {
          auto& args = *reinterpret_cast<const D3DDrawIndexedInstancedArguments*>(stream);
          breadcrumb_begin(header.command, args.index_count_per_instance, args.instance_count,
                           args.start_index_location);
          command_list->DrawIndexedInstanced(args.index_count_per_instance, args.instance_count,
                                             args.start_index_location, args.base_vertex_location,
                                             args.start_instance_location);
          breadcrumb_end();
        }
        draw_tag = 0;
      } break;
      case Command::kD3DDrawInstanced: {
        if (current_pipeline_state != nullptr) {
          auto& args = *reinterpret_cast<const D3DDrawInstancedArguments*>(stream);
          breadcrumb_begin(header.command, args.vertex_count_per_instance, args.instance_count,
                           args.start_vertex_location);
          command_list->DrawInstanced(args.vertex_count_per_instance, args.instance_count,
                                      args.start_vertex_location, args.start_instance_location);
          breadcrumb_end();
        }
        draw_tag = 0;
      } break;
      case Command::kD3DBeginQuery: {
        auto& args = *reinterpret_cast<const D3DQueryArguments*>(stream);
        command_list->BeginQuery(args.query_heap, args.type, args.index);
      } break;
      case Command::kD3DEndQuery: {
        auto& args = *reinterpret_cast<const D3DQueryArguments*>(stream);
        command_list->EndQuery(args.query_heap, args.type, args.index);
      } break;
      case Command::kD3DResolveQueryData: {
        auto& args = *reinterpret_cast<const D3DResolveQueryDataArguments*>(stream);
        command_list->ResolveQueryData(args.query_heap, args.type, args.start_index,
                                       args.num_queries, args.destination_buffer,
                                       args.aligned_destination_buffer_offset);
      } break;
      case Command::kD3DIASetIndexBuffer: {
        auto view = reinterpret_cast<const D3D12_INDEX_BUFFER_VIEW*>(stream);
        command_list->IASetIndexBuffer(view->Format != DXGI_FORMAT_UNKNOWN ? view : nullptr);
      } break;
      case Command::kD3DIASetPrimitiveTopology: {
        command_list->IASetPrimitiveTopology(
            *reinterpret_cast<const D3D12_PRIMITIVE_TOPOLOGY*>(stream));
      } break;
      case Command::kD3DIASetVertexBuffers: {
        static_assert(alignof(D3D12_VERTEX_BUFFER_VIEW) <= alignof(uintmax_t));
        auto& args = *reinterpret_cast<const D3DIASetVertexBuffersHeader*>(stream);
        command_list->IASetVertexBuffers(args.start_slot, args.num_views,
                                         reinterpret_cast<const D3D12_VERTEX_BUFFER_VIEW*>(
                                             reinterpret_cast<const uint8_t*>(stream) +
                                             rex::align(sizeof(D3DIASetVertexBuffersHeader),
                                                        alignof(D3D12_VERTEX_BUFFER_VIEW))));
      } break;
      case Command::kD3DOMSetBlendFactor: {
        command_list->OMSetBlendFactor(reinterpret_cast<const FLOAT*>(stream));
      } break;
      case Command::kD3DOMSetRenderTargets: {
        auto& args = *reinterpret_cast<const D3DOMSetRenderTargetsArguments*>(stream);
        command_list->OMSetRenderTargets(
            args.num_render_target_descriptors, args.render_target_descriptors,
            args.rts_single_handle_to_descriptor_range ? TRUE : FALSE,
            args.depth_stencil ? &args.depth_stencil_descriptor : nullptr);
      } break;
      case Command::kD3DOMSetStencilRef: {
        command_list->OMSetStencilRef(*reinterpret_cast<const UINT*>(stream));
      } break;
      case Command::kD3DResourceBarrier: {
        static_assert(alignof(D3D12_RESOURCE_BARRIER) <= alignof(uintmax_t));
        command_list->ResourceBarrier(
            *reinterpret_cast<const UINT*>(stream),
            reinterpret_cast<const D3D12_RESOURCE_BARRIER*>(
                reinterpret_cast<const uint8_t*>(stream) +
                rex::align(sizeof(UINT), alignof(D3D12_RESOURCE_BARRIER))));
      } break;
      case Command::kRSSetScissorRect: {
        command_list->RSSetScissorRects(1, reinterpret_cast<const D3D12_RECT*>(stream));
      } break;
      case Command::kRSSetViewport: {
        command_list->RSSetViewports(1, reinterpret_cast<const D3D12_VIEWPORT*>(stream));
      } break;
      case Command::kD3DSetComputeRoot32BitConstants: {
        auto args = reinterpret_cast<const SetRoot32BitConstantsHeader*>(stream);
        command_list->SetComputeRoot32BitConstants(args->root_parameter_index,
                                                   args->num_32bit_values_to_set, args + 1,
                                                   args->dest_offset_in_32bit_values);
      } break;
      case Command::kD3DSetGraphicsRoot32BitConstants: {
        auto args = reinterpret_cast<const SetRoot32BitConstantsHeader*>(stream);
        command_list->SetGraphicsRoot32BitConstants(args->root_parameter_index,
                                                    args->num_32bit_values_to_set, args + 1,
                                                    args->dest_offset_in_32bit_values);
      } break;
      case Command::kD3DSetComputeRootConstantBufferView: {
        auto& args = *reinterpret_cast<const SetRootConstantBufferViewArguments*>(stream);
        command_list->SetComputeRootConstantBufferView(args.root_parameter_index,
                                                       args.buffer_location);
      } break;
      case Command::kD3DSetGraphicsRootConstantBufferView: {
        auto& args = *reinterpret_cast<const SetRootConstantBufferViewArguments*>(stream);
        command_list->SetGraphicsRootConstantBufferView(args.root_parameter_index,
                                                        args.buffer_location);
      } break;
      case Command::kD3DSetComputeRootDescriptorTable: {
        auto& args = *reinterpret_cast<const SetRootDescriptorTableArguments*>(stream);
        command_list->SetComputeRootDescriptorTable(args.root_parameter_index,
                                                    args.base_descriptor);
      } break;
      case Command::kD3DSetGraphicsRootDescriptorTable: {
        auto& args = *reinterpret_cast<const SetRootDescriptorTableArguments*>(stream);
        command_list->SetGraphicsRootDescriptorTable(args.root_parameter_index,
                                                     args.base_descriptor);
      } break;
      case Command::kD3DSetComputeRootShaderResourceView: {
        auto& args = *reinterpret_cast<const SetRootConstantBufferViewArguments*>(stream);
        command_list->SetComputeRootShaderResourceView(args.root_parameter_index,
                                                       args.buffer_location);
      } break;
      case Command::kD3DSetGraphicsRootShaderResourceView: {
        auto& args = *reinterpret_cast<const SetRootConstantBufferViewArguments*>(stream);
        command_list->SetGraphicsRootShaderResourceView(args.root_parameter_index,
                                                        args.buffer_location);
      } break;
      case Command::kD3DSetComputeRootSignature: {
        command_list->SetComputeRootSignature(
            *reinterpret_cast<ID3D12RootSignature* const*>(stream));
      } break;
      case Command::kD3DSetGraphicsRootSignature: {
        command_list->SetGraphicsRootSignature(
            *reinterpret_cast<ID3D12RootSignature* const*>(stream));
      } break;
      case Command::kD3DSetComputeRootUnorderedAccessView: {
        auto& args = *reinterpret_cast<const SetRootConstantBufferViewArguments*>(stream);
        command_list->SetComputeRootUnorderedAccessView(args.root_parameter_index,
                                                        args.buffer_location);
      } break;
      case Command::kD3DSetGraphicsRootUnorderedAccessView: {
        auto& args = *reinterpret_cast<const SetRootConstantBufferViewArguments*>(stream);
        command_list->SetGraphicsRootUnorderedAccessView(args.root_parameter_index,
                                                         args.buffer_location);
      } break;
      case Command::kSetDescriptorHeaps: {
        auto& args = *reinterpret_cast<const SetDescriptorHeapsArguments*>(stream);
        UINT num_descriptor_heaps = 0;
        ID3D12DescriptorHeap* descriptor_heaps[2];
        if (args.cbv_srv_uav_descriptor_heap != nullptr) {
          descriptor_heaps[num_descriptor_heaps++] = args.cbv_srv_uav_descriptor_heap;
        }
        if (args.sampler_descriptor_heap != nullptr) {
          descriptor_heaps[num_descriptor_heaps++] = args.sampler_descriptor_heap;
        }
        command_list->SetDescriptorHeaps(num_descriptor_heaps, descriptor_heaps);
      } break;
      case Command::kD3DSetPipelineState: {
        current_pipeline_state = *reinterpret_cast<ID3D12PipelineState* const*>(stream);
        if (current_pipeline_state) {
          command_list->SetPipelineState(current_pipeline_state);
        }
      } break;
      case Command::kSetPipelineStateHandle: {
        current_pipeline_state =
            command_processor_.GetD3D12PipelineByHandle(*reinterpret_cast<void* const*>(stream));
        if (current_pipeline_state) {
          command_list->SetPipelineState(current_pipeline_state);
        }
      } break;
      case Command::kD3DSetSamplePositions: {
        if (command_list_1 != nullptr) {
          auto& args = *reinterpret_cast<const D3DSetSamplePositionsArguments*>(stream);
          command_list_1->SetSamplePositions(
              args.num_samples_per_pixel, args.num_pixels,
              (args.num_samples_per_pixel && args.num_pixels)
                  ? const_cast<D3D12_SAMPLE_POSITION*>(args.sample_positions)
                  : nullptr);
        }
      } break;
      case Command::kBeginDebugMarker: {
        auto& args = *reinterpret_cast<const DebugMarkerHeader*>(stream);
        const char* label_name = reinterpret_cast<const char*>(
            reinterpret_cast<const uint8_t*>(stream) + sizeof(DebugMarkerHeader));
        command_list->BeginEvent(1, label_name, static_cast<UINT>(args.label_length + 1));
      } break;
      case Command::kEndDebugMarker: {
        command_list->EndEvent();
      } break;
      case Command::kInsertDebugMarker: {
        auto& args = *reinterpret_cast<const DebugMarkerHeader*>(stream);
        const char* label_name = reinterpret_cast<const char*>(
            reinterpret_cast<const uint8_t*>(stream) + sizeof(DebugMarkerHeader));
        command_list->SetMarker(1, label_name, static_cast<UINT>(args.label_length + 1));
      } break;
      case Command::kXboxDrawTag: {
        draw_tag = *reinterpret_cast<const uint32_t*>(stream);
      } break;
      default:
        assert_unhandled_case(header.command);
        break;
    }
#if defined(REXGLUE_XBOX_UWP)
    if (xbox_trace_command) {
      REXGPU_INFO("Xbox D3D12 replay {} command {} enum={}: after",
                  xbox_startup_replay_index, xbox_command_index, uint32_t(header.command));
      rex::FlushLogging();
    }
    ++xbox_command_index;
#endif
    stream += header.arguments_size_elements;
    stream_remaining -= header.arguments_size_elements;
  }
#if defined(REXGLUE_XBOX_UWP)
  if (xbox_trace_replay) {
    REXGPU_INFO("Xbox D3D12 replay {}: end commands={} traced={}",
                xbox_startup_replay_index, xbox_command_index, std::min(xbox_command_index, 256u));
    rex::FlushLogging();
  }
#endif
  if (breadcrumb_list) {
    breadcrumb_list->Release();
  }
}

void* DeferredCommandList::WriteCommand(Command command, size_t arguments_size_bytes) {
  size_t arguments_size_elements =
      (arguments_size_bytes + sizeof(uintmax_t) - 1) / sizeof(uintmax_t);
  size_t offset = command_stream_.size();
  command_stream_.resize(offset + kCommandHeaderSizeElements + arguments_size_elements);
  CommandHeader& header = *reinterpret_cast<CommandHeader*>(command_stream_.data() + offset);
  header.command = command;
  header.arguments_size_elements = uint32_t(arguments_size_elements);
  return command_stream_.data() + (offset + kCommandHeaderSizeElements);
}

}  // namespace rex::graphics::d3d12
