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

#include <bit>
#include <algorithm>
#include <array>
#include <chrono>
#include <cinttypes>
#include <cmath>
#include <cstring>
#include <string_view>
#include <utility>

#include <format>

#include <rex/bit.h>
#include <rex/platform/perf.h>
#include <rex/logging/log_category.h>
#include <rex/chrono.h>
#include "gpu/xenos/command_processor.h"
#include "gpu/xenos/draw_range_gather.h"
#include "gpu/xenos/xenos_graphics_driver_base.h"
#include "gpu/xenos/guest_endian.h"
#include "gpu/xenos/physical_memory.h"
#include "gpu/xenos/xenos_counters.h"
#include "gpu/xenos/pipeline/shader/shader.h"
#include "gpu/xenos/shared_memory.h"
#include <rex/xenos/texture.h>
#include "gpu/xenos/sampler_info.h"
#include <rex/xenos/fetch.h>
#include <rex/xenos/format.h>
#include <rex/xenos/packet.h>
#include <rex/xenos/state.h>
#include <rex/assert.h>
#include <rex/math.h>
#include <rex/memory.h>
#include <rex/memory/stream.h>
#include <rex/utility.h>
#include <rex/platform/sync.h>

namespace rex::gpu {

using namespace rex::xenos;

namespace {

log::OncePerKey<1> store_failed_once;

void WarnIfStoreFailed(const Result<void>& stored, u32 address) {
  if (!stored) {
    REXGPU_WARN_ONCE(store_failed_once, 0, "GPU: Store to physical {:08X} failed, {}",
                     address & kPhysicalAddressMask, stored.error().message);
  }
}

void StoreReleaseHost(IPhysicalMemory& memory, u32 address, u32 value) {
  WarnIfStoreFailed(memory.StoreRelease32(address & kPhysicalAddressMask, value), address);
}

/** Stores a GPU dword with the swap in the operand's low 2 bits. */
void StoreReleaseSwapped(IPhysicalMemory& memory, u32 operand, u32 value) {
  WarnIfStoreFailed(StoreReleaseWithEndian(memory, operand, value), operand & ~u32(3));
}

/** Loads a GPU dword with the swap in the operand's low 2 bits, or 0 past physical memory. */
u32 LoadAcquireSwapped(IPhysicalMemory& memory, u32 operand) {
  return LoadAcquireWithEndian(memory, operand).value_or(0);
}

constexpr u32 kRegisterCount = static_cast<u32>(xenos::RegisterFile::kRegisterCount);

using RegisterBits = std::array<u64, (kRegisterCount + 63) / 64>;

struct RegisterRunMasks {
  RegisterBits unknown{};
  /** Registers WriteRegister must see one at a time: handlers with side effects and constants. */
  RegisterBits per_register{};
};

// GetRegisterInfo is a switch over every register; these are one bit per register.
const RegisterRunMasks& GetRegisterRunMasks() {
  static const RegisterRunMasks kMasks = [] {
    RegisterRunMasks masks;
    const auto set = [](RegisterBits& bits, u32 index) {
      bits[index >> 6] |= u64{1} << (index & 63);
    };
    for (u32 i = 0; i < kRegisterCount; ++i) {
      if (xenos::RegisterFile::GetRegisterInfo(i) == nullptr) {
        set(masks.unknown, i);
      }
    }
    constexpr std::pair<xenos::Register, xenos::Register> kPerRegister[] = {
        {xenos::Register::SCRATCH_REG0, xenos::Register::SCRATCH_REG7},
        {xenos::Register::COHER_STATUS_HOST, xenos::Register::COHER_STATUS_HOST},
        {xenos::Register::DC_LUT_RW_INDEX, xenos::Register::DC_LUT_30_COLOR},
        {xenos::Register::SHADER_CONSTANT_000_X, xenos::Register::SHADER_CONSTANT_511_W},
        {xenos::Register::SHADER_CONSTANT_FETCH_00_0, xenos::Register::SHADER_CONSTANT_FETCH_31_5},
        {xenos::Register::SHADER_CONSTANT_BOOL_000_031, xenos::Register::SHADER_CONSTANT_LOOP_31},
    };
    for (const auto& [first, last] : kPerRegister) {
      for (u32 i = std::to_underlying(first); i <= std::to_underlying(last); ++i) {
        set(masks.per_register, i);
      }
    }
    return masks;
  }();
  return kMasks;
}

bool IsKnownRegister(u32 index) {
  return ((GetRegisterRunMasks().unknown[index >> 6] >> (index & 63)) & 1) == 0;
}

/** The first index in [index, end) whose bit is set, or end. */
u32 FindNextRegister(const RegisterBits& bits, u32 index, u32 end) {
  while (index < end) {
    const u64 word = bits[index >> 6] >> (index & 63);
    if (word != 0) {
      return std::min(end, index + static_cast<u32>(std::countr_zero(word)));
    }
    index = (index | 63) + 1;
  }
  return end;
}

}  // namespace

CommandProcessor::CommandProcessor(XenosGraphicsDriverBase* graphics_system, const TitleInfo& info,
                                   IPhysicalMemory& memory, IPhysicalWriteWatch& watch,
                                   IGuestInterrupts& interrupts)
    : title_info_(info),
      physical_memory_(memory),
      write_watch_(watch),
      guest_interrupts_(interrupts),
      graphics_system_(graphics_system),
      register_file_(graphics_system_->GetRegisterFile()),
      worker_running_(true),
      write_ptr_index_event_(rex::platform::Event::CreateAutoResetEvent(false)),
      write_ptr_index_(0) {
  REX_ASSERT(write_ptr_index_event_ != nullptr);
}

CommandProcessor::~CommandProcessor() = default;

bool CommandProcessor::Initialize() {
  alu::Precision alu_precision;
  alu_precision.exact_scalar_estimates = GetXenosSettings().alu_exact_scalar_estimates.Get();
  alu_precision.round_toward_zero = GetXenosSettings().alu_round_toward_zero.Get();
  alu_precision.all_vertex_results = GetXenosSettings().alu_precision_all_vertex_results.Get();
  alu_precision.pixel_shaders = GetXenosSettings().alu_precision_pixel_shaders.Get();
  SetAluPrecision(alu_precision);
  SetFloat16ExtendedRange(GetXenosSettings().float16_extended_range.Get());
  SetFloat16ExtendedRangeRenderTargets(
      GetXenosSettings().float16_extended_range_render_targets.Get());
  // Only the guard band reads these, so a title that never writes them keeps a sane band.
  if (GetXenosSettings().guard_band.Get()) {
    register_file_->SetGuardBandAdjustResetValues();
  }
  for (u32 i = 0; i < 256; ++i) {
    u32 value = i * 0x3FF / 0xFF;
    xenos::reg::DC_LUT_30_COLOR& gamma_ramp_entry = gamma_ramp_256_entry_table_[i];
    gamma_ramp_entry.color_10_blue = value;
    gamma_ramp_entry.color_10_green = value;
    gamma_ramp_entry.color_10_red = value;
  }
  for (u32 i = 0; i < 128; ++i) {
    xenos::reg::DC_LUT_PWL_DATA gamma_ramp_entry = {};
    gamma_ramp_entry.base = (i * 0xFFFF / 0x7F) & ~UINT32_C(0x3F);
    gamma_ramp_entry.delta = i < 0x7F ? 0x200 : 0;
    for (u32 j = 0; j < 3; ++j) {
      gamma_ramp_pwl_rgb_[i][j] = gamma_ramp_entry;
    }
  }

  worker_running_ = true;
  auto thread = guest_interrupts_.StartHostThread("GPU Commands", [this](const std::stop_token&) {
    worker_thread_id_ = std::this_thread::get_id();
    WorkerThreadMain();
  });
  if (!thread) {
    REXGPU_ERROR("Unable to start the command processor thread, {}", thread.error().message);
    return false;
  }
  worker_thread_ = std::move(*thread);

  return true;
}

void CommandProcessor::Shutdown() {
  worker_running_ = false;
  write_ptr_index_event_->Set();
  worker_thread_ = ScopeGuard();
}

void CommandProcessor::InitializeShaderStorage(
    [[maybe_unused]] const std::filesystem::path& cache_root, [[maybe_unused]] u32 title_id,
    [[maybe_unused]] bool blocking) {}

void CommandProcessor::RunOnGpuCompletion(GpuCompletionQueue::Work work) {
  const u64 submission = GetGpuSubmissionOfRecordedWork();
  if (submission <= GetGpuCompletedSubmission() && gpu_completion_queue_.empty()) {
    work(true);
    return;
  }
  gpu_completion_queue_.Enqueue(submission, std::move(work));
}

bool CommandProcessor::AcquireOcclusionQueryIndex(u32& host_index_out) {
  if (occlusion_query_cursor_ >= kMaxOcclusionQueries) {
    occlusion_query_cursor_ = 0;
  }
  host_index_out = occlusion_query_cursor_++;
  return true;
}

void CommandProcessor::InvalidateAllVertexBufferResidency() {
  vertex_buffers_in_sync_[0] = 0;
  vertex_buffers_in_sync_[1] = 0;
}

void CommandProcessor::InvalidateVertexBufferResidency(u32 vfetch_index) {
  if (vfetch_index >= kVertexFetchCount) {
    return;
  }
  vertex_buffers_in_sync_[vfetch_index >> 6] &= ~(static_cast<u64>(1) << (vfetch_index & 63));
}

void CommandProcessor::InvalidateVertexBufferResidencyRange(u32 first_vfetch, u32 last_vfetch) {
  if (first_vfetch > last_vfetch) {
    std::swap(first_vfetch, last_vfetch);
  }
  if (first_vfetch >= kVertexFetchCount) {
    return;
  }
  last_vfetch = std::min(last_vfetch, static_cast<u32>(kVertexFetchCount - 1));
  for (u32 vfetch_index = first_vfetch; vfetch_index <= last_vfetch; ++vfetch_index) {
    InvalidateVertexBufferResidency(vfetch_index);
  }
}

void CommandProcessor::RevalidateVertexBufferResidency(u64 memory_generation) {
  if (!GetXenosSettings().vertex_buffer_cpu_write_sync.Get()) {
    return;
  }
  RevalidateVertexFetchSync(vertex_buffers_in_sync_, vertex_buffers_sync_generation_,
                            memory_generation);
}

bool CommandProcessor::GetIndexRangeRequestIndices(VertexIndexRange& indices_out) const {
  if (!GetXenosSettings().index_range_requests.Get()) {
    return false;
  }
  return GetRegisterVertexIndexRange(*register_file_, indices_out);
}

bool CommandProcessor::IsWorkerThread() {
  return worker_thread_id_.load() == std::this_thread::get_id();
}

bool CommandProcessor::HasPendingFns() {
  std::lock_guard lock(pending_mutex_);
  return !pending_fns_.empty();
}

void CommandProcessor::RunPendingFns() {
  while (true) {
    rex::MoveOnlyFunction<void()> fn;
    {
      std::lock_guard lock(pending_mutex_);
      if (pending_fns_.empty()) {
        return;
      }
      fn = std::move(pending_fns_.front());
      pending_fns_.pop();
    }
    fn();
  }
}

void CommandProcessor::CallInThread(rex::MoveOnlyFunction<void()> fn) {
  if (!HasPendingFns() && IsWorkerThread()) {
    fn();
    return;
  }
  {
    std::lock_guard lock(pending_mutex_);
    pending_fns_.push(std::move(fn));
  }
  write_ptr_index_event_->Set();
}

void CommandProcessor::CallInThreadAndWait(rex::MoveOnlyFunction<void()> fn) {
  if (!worker_running_ || IsWorkerThread()) {
    fn();
    return;
  }
  platform::Fence fence;
  CallInThread([&fn, &fence]() {
    fn();
    fence.Signal();
  });
  fence.Wait();
}

void CommandProcessor::CallInThreadNoWait(rex::MoveOnlyFunction<void()> fn) {
  if (!worker_running_ || IsWorkerThread()) {
    fn();
    return;
  }
  CallInThread(std::move(fn));
}

void CommandProcessor::ClearCaches() {}

void CommandProcessor::InvalidateGPUMemory() {}

ReadbackResolveMode CommandProcessor::GetReadbackResolveMode(
    bool legacy_readback_resolve_enabled) const {
  const XenosSettings& xenos_settings = GetXenosSettings();
  return readback::SelectResolveMode(
      readback::ParseResolveMode(xenos_settings.readback_resolve.Get()),
      xenos_settings.readback_resolve.GetLayer() != SettingLayer::kDefault,
      legacy_readback_resolve_enabled);
}

void CommandProcessor::NoteResolveForAccess(u32 address, u32 length, u64 submission,
                                            bool copyable) {
  IPhysicalReadWatch* const read_watch = write_watch_.GetReadWatch();
  if (!resolve_read_watch_) {
    resolve_read_watch_ = std::make_unique<ResolveReadWatch>(
        SharedMemory::kBufferSize,
        [this](std::span<const PhysicalRange> ranges) { return CopyResolveOutputToGuest(ranges); });
    resolve_read_listener_.watch = resolve_read_watch_.get();
    resolve_read_listener_guard_ = read_watch->AddReadListener(resolve_read_listener_);
  }
  resolve_read_watch_->NoteResolve(address, length, submission, copyable);
  // Armed only once the output is recorded, so an access on the previous watch takes the new one.
  read_watch->WatchPhysicalReads({address, length});
}

void CommandProcessor::OnResolveOutputSubmitted(u64 submission) {
  if (!resolve_read_watch_) {
    return;
  }
  IPhysicalReadWatch* const read_watch = write_watch_.GetReadWatch();
  for (const PhysicalRange& range : resolve_read_watch_->OnSubmitted(submission)) {
    read_watch->WatchPhysicalReads(range);
  }
}

void CommandProcessor::ShutdownResolveReadWatch() {
  // Waits for read watch callbacks running without the lock, which may be copying.
  resolve_read_listener_guard_.Reset();
  resolve_read_watch_.reset();
  resolve_read_listener_.watch = nullptr;
}

bool CommandProcessor::CopyResolveOutputToGuest(
    [[maybe_unused]] std::span<const PhysicalRange> ranges) {
  return false;
}

bool CommandProcessor::IsWrittenByGPU([[maybe_unused]] PhysicalRange range) const {
  return false;
}

bool CommandProcessor::IsReadbackMemexportEnabled() const {
  if (driver_readback_memexport_ != nullptr &&
      driver_readback_memexport_->GetLayer() != SettingLayer::kDefault) {
    return driver_readback_memexport_->Get();
  }
  return GetXenosSettings().readback_memexport.Get();
}

const XenosSettings& CommandProcessor::GetXenosSettings() const {
  return *graphics_system_;
}

void CommandProcessor::SetDesiredSwapPostEffect(SwapPostEffect swap_post_effect) {
  if (swap_post_effect_desired_ == swap_post_effect) {
    return;
  }
  swap_post_effect_desired_ = swap_post_effect;
  CallInThread([this, swap_post_effect]() { swap_post_effect_actual_ = swap_post_effect; });
}

void CommandProcessor::WorkerThreadMain() {
  if (!SetupContext()) {
    REXGPU_FATAL("Unable to setup command processor internal state");
  }

  while (worker_running_) {
    RunPendingFns();

    u32 write_ptr_index = write_ptr_index_.load();
    if (write_ptr_index == 0xBAADF00D || read_ptr_index_ == write_ptr_index) {
      REX_PROFILE_SCOPE_TEXT("gpu", "rex::gpu::CommandProcessor::Stall");
#ifdef REXGLUE_ENABLE_PERF_COUNTERS
      const u64 idle_start = rex::Clock::GetHostTickCount();
#endif
      PrepareForWait();
      do {
        // Completion work waiting for the GPU is polled more often.
        const bool gpu_completions = HasPendingGpuCompletions();
        if (gpu_completions) {
          PollGpuCompletions();
        }
        const int wait_time_ms = gpu_completions ? 1 : 5;
        rex::platform::Wait(write_ptr_index_event_.get(), true,
                            std::chrono::milliseconds(wait_time_ms));
        write_ptr_index = write_ptr_index_.load();
      } while (worker_running_ && !HasPendingFns() &&
               (write_ptr_index == 0xBAADF00D || read_ptr_index_ == write_ptr_index));
      ReturnFromWait();
#ifdef REXGLUE_ENABLE_PERF_COUNTERS
      REX_PERF_ADD("cp_idle_us", HostMicrosecondsSince(idle_start));
#endif
      if (!worker_running_ || HasPendingFns()) {
        continue;
      }
    }
    REX_ASSERT(read_ptr_index_ != write_ptr_index);

    if (primary_buffer_size_ != 0) {
      // The ring size is a power of two.
      REX_PERF_ADD("pm4_burst_dwords",
                   (write_ptr_index - read_ptr_index_) & (primary_buffer_size_ / 4 - 1));
    }
    read_ptr_index_ = ExecutePrimaryBuffer(read_ptr_index_, write_ptr_index);

    PublishReadPointer(read_ptr_index_);
  }

  RunPendingFns();
  ShutdownContext();
}

bool CommandProcessor::SetupContext() {
  return true;
}

void CommandProcessor::ShutdownContext() {
  // Backends retire what completed before this; what is left never runs.
  gpu_completion_queue_.Clear();
}

void CommandProcessor::InitializeRingBuffer(u32 ptr, u32 size_log2) {
  CallInThreadNoWait([this, ptr, size_log2]() {
    read_ptr_index_ = 0;
    read_ptr_published_ = 0;
    primary_buffer_ptr_ = ptr;
    primary_buffer_size_ = static_cast<u32>(1) << (size_log2 + 3);
  });
}

void CommandProcessor::EnableReadPointerWriteBack(u32 ptr, u32 block_size_log2) {
  CallInThreadNoWait([this, ptr, block_size_log2]() {
    read_ptr_writeback_ptr_ = ptr;
    // RB_BLKSZ is log2 of quadwords, at most 19.
    read_ptr_update_freq_ = (UINT32_C(1) << std::min<u32>(block_size_log2, 19)) * 2;
    PublishReadPointer(read_ptr_index_);
  });
}

void CommandProcessor::PublishReadPointer(u32 index) {
  if (!read_ptr_writeback_ptr_) {
    return;
  }
  StoreReleaseHost(physical_memory_, read_ptr_writeback_ptr_, index);
  read_ptr_published_ = index;
  REX_PERF_INC("pm4_read_ptr_writebacks");
}

void CommandProcessor::UpdateWritePointer(u32 value) {
  write_ptr_index_ = value;
  write_ptr_index_event_->Set();
}

u32 CommandProcessor::ReadRegisterValue(u32 index) const {
  // Register waits and copies see the same moving line counter as CPU reads.
  if (index == std::to_underlying(xenos::Register::D1MODE_V_COUNTER) &&
      GetXenosSettings().v_counter_scanout.Get()) {
    return graphics_system_->ReadVCounter();
  }
  // Registers the CPU always reads as one value read the same here.
  if (const auto constant = xenos::ReadConstantRegister(index)) {
    return *constant;
  }
  if (index < xenos::RegisterFile::kRegisterCount) {
    return register_file_->values[index];
  }
  auto it = extended_register_values_.find(index);
  return it != extended_register_values_.end() ? it->second : 0;
}

void CommandProcessor::WriteRegister(u32 index, u32 value) {
  xenos::RegisterFile& regs = *register_file_;
  if (index >= xenos::RegisterFile::kRegisterCount) {
    auto [it, inserted] = extended_register_values_.insert_or_assign(index, value);
    (void)it;
    if (inserted) {
      REXGPU_WARN("register index {} is out of bounds and stored as an extended register", index);
    }
    return;
  }

  // Volatile for the WAIT_REG_MEM loop.
  const_cast<volatile u32&>(regs.values[index]) = value;
  if (!IsKnownRegister(index)) [[unlikely]] {
    REXGPU_WARN_ONCE(unknown_write_once_, index, "GPU: Write to unknown register ({:04X} = {:08X})",
                     index, value);
  }

  if (index >= std::to_underlying(xenos::Register::SCRATCH_REG0) &&
      index <= std::to_underlying(xenos::Register::SCRATCH_REG7)) {
    u32 scratch_reg = index - std::to_underlying(xenos::Register::SCRATCH_REG0);
    if ((1 << scratch_reg) & regs.values[std::to_underlying(xenos::Register::SCRATCH_UMSK)]) {
      u32 scratch_addr = regs.values[std::to_underlying(xenos::Register::SCRATCH_ADDR)];
      u32 mem_addr = scratch_addr + (scratch_reg * 4);
      AwaitGpuCompletionsBeforeGuestWrite();
      StoreReleaseHost(physical_memory_, mem_addr, value);
    }
  } else {
    switch (index) {
      // A COHER write sets the dirty flag so the next WAIT_REG_MEM blocks until memory syncs.
      case std::to_underlying(xenos::Register::COHER_STATUS_HOST): {
        const_cast<volatile u32&>(regs.values[index]) |= UINT32_C(0x80000000);
      } break;

      case std::to_underlying(xenos::Register::DC_LUT_RW_INDEX): {
        gamma_ramp_rw_component_ = 0;
      } break;

      case std::to_underlying(xenos::Register::DC_LUT_SEQ_COLOR): {
        REX_ASSERT((regs[std::to_underlying(xenos::Register::DC_LUT_RW_MODE)] & 0b1) == 0);
        auto gamma_ramp_rw_index = regs.Get<xenos::reg::DC_LUT_RW_INDEX>();
        // DC_LUT_SEQ_COLOR is ordered red, green, blue but the write enable mask blue, green, red.
        bool write_gamma_ramp_component =
            (regs[std::to_underlying(xenos::Register::DC_LUT_WRITE_EN_MASK)] &
             (UINT32_C(1) << (2 - gamma_ramp_rw_component_))) != 0;
        if (write_gamma_ramp_component) {
          xenos::reg::DC_LUT_30_COLOR& gamma_ramp_entry =
              gamma_ramp_256_entry_table_[gamma_ramp_rw_index.rw_index];
          // Bits 0:5 are hardwired to zero.
          u32 gamma_ramp_seq_color = regs.Get<xenos::reg::DC_LUT_SEQ_COLOR>().seq_color >> 6;
          switch (gamma_ramp_rw_component_) {
            case 0:
              gamma_ramp_entry.color_10_red = gamma_ramp_seq_color;
              break;
            case 1:
              gamma_ramp_entry.color_10_green = gamma_ramp_seq_color;
              break;
            case 2:
              gamma_ramp_entry.color_10_blue = gamma_ramp_seq_color;
              break;
            default:
              REX_UNHANDLED_CASE(gamma_ramp_rw_component_);
              break;
          }
        }
        if (++gamma_ramp_rw_component_ >= 3) {
          gamma_ramp_rw_component_ = 0;
          xenos::reg::DC_LUT_RW_INDEX new_gamma_ramp_rw_index = gamma_ramp_rw_index;
          ++new_gamma_ramp_rw_index.rw_index;
          WriteRegister(std::to_underlying(xenos::Register::DC_LUT_RW_INDEX),
                        std::bit_cast<u32>(new_gamma_ramp_rw_index));
        }
        if (write_gamma_ramp_component) {
          OnGammaRamp256EntryTableValueWritten();
        }
      } break;

      case std::to_underlying(xenos::Register::DC_LUT_PWL_DATA): {
        REX_ASSERT((regs[std::to_underlying(xenos::Register::DC_LUT_RW_MODE)] & 0b1) != 0);
        auto gamma_ramp_rw_index = regs.Get<xenos::reg::DC_LUT_RW_INDEX>();
        // Bit 7 of the index is ignored for PWL.
        u32 gamma_ramp_rw_index_pwl = gamma_ramp_rw_index.rw_index & 0x7F;
        bool write_gamma_ramp_component =
            (regs[std::to_underlying(xenos::Register::DC_LUT_WRITE_EN_MASK)] &
             (UINT32_C(1) << (2 - gamma_ramp_rw_component_))) != 0;
        if (write_gamma_ramp_component) {
          xenos::reg::DC_LUT_PWL_DATA& gamma_ramp_entry =
              gamma_ramp_pwl_rgb_[gamma_ramp_rw_index_pwl][gamma_ramp_rw_component_];
          auto gamma_ramp_value = regs.Get<xenos::reg::DC_LUT_PWL_DATA>();
          // Bits 0:5 are hardwired to zero.
          gamma_ramp_entry.base = gamma_ramp_value.base & ~UINT32_C(0x3F);
          gamma_ramp_entry.delta = gamma_ramp_value.delta & ~UINT32_C(0x3F);
        }
        if (++gamma_ramp_rw_component_ >= 3) {
          gamma_ramp_rw_component_ = 0;
          xenos::reg::DC_LUT_RW_INDEX new_gamma_ramp_rw_index = gamma_ramp_rw_index;
          new_gamma_ramp_rw_index.rw_index = (gamma_ramp_rw_index.rw_index & ~UINT32_C(0x7F)) |
                                             ((gamma_ramp_rw_index_pwl + 1) & 0x7F);
          WriteRegister(std::to_underlying(xenos::Register::DC_LUT_RW_INDEX),
                        std::bit_cast<u32>(new_gamma_ramp_rw_index));
        }
        if (write_gamma_ramp_component) {
          OnGammaRampPWLValueWritten();
        }
      } break;

      case std::to_underlying(xenos::Register::DC_LUT_30_COLOR): {
        REX_ASSERT((regs[std::to_underlying(xenos::Register::DC_LUT_RW_MODE)] & 0b1) == 0);
        auto gamma_ramp_rw_index = regs.Get<xenos::reg::DC_LUT_RW_INDEX>();
        u32 gamma_ramp_write_enable_mask =
            regs[std::to_underlying(xenos::Register::DC_LUT_WRITE_EN_MASK)] & 0b111;
        if (gamma_ramp_write_enable_mask) {
          xenos::reg::DC_LUT_30_COLOR& gamma_ramp_entry =
              gamma_ramp_256_entry_table_[gamma_ramp_rw_index.rw_index];
          auto gamma_ramp_value = regs.Get<xenos::reg::DC_LUT_30_COLOR>();
          if (gamma_ramp_write_enable_mask & 0b001) {
            gamma_ramp_entry.color_10_blue = gamma_ramp_value.color_10_blue;
          }
          if (gamma_ramp_write_enable_mask & 0b010) {
            gamma_ramp_entry.color_10_green = gamma_ramp_value.color_10_green;
          }
          if (gamma_ramp_write_enable_mask & 0b100) {
            gamma_ramp_entry.color_10_red = gamma_ramp_value.color_10_red;
          }
        }
        gamma_ramp_rw_component_ = 0;
        xenos::reg::DC_LUT_RW_INDEX new_gamma_ramp_rw_index = gamma_ramp_rw_index;
        ++new_gamma_ramp_rw_index.rw_index;
        WriteRegister(std::to_underlying(xenos::Register::DC_LUT_RW_INDEX),
                      std::bit_cast<u32>(new_gamma_ramp_rw_index));
        if (gamma_ramp_write_enable_mask) {
          OnGammaRamp256EntryTableValueWritten();
        }
      } break;

      default:
        break;
    }
  }
}

void CommandProcessor::WriteRegistersFromMem(u32 start_index, u32* base, u32 num_registers) {
  const RegisterRunMasks& masks = GetRegisterRunMasks();
  const u32 end = start_index + num_registers;
  const u32 file_end = std::min(end, kRegisterCount);
  u32 index = start_index;
  // In register order, so a handler sees the earlier registers of the run and not the later ones.
  // The copy is not volatile: the WAIT_REG_MEM poll rereads after out-of-line calls, and guest MMIO
  // writes to the file were never ordered by the volatile store in WriteRegister.
  while (index < file_end) {
    const u32 next = FindNextRegister(masks.per_register, index, file_end);
    if (next != index) {
      memory::copy_and_swap(register_file_->values + index, base + (index - start_index),
                            next - index);
      for (u32 i = FindNextRegister(masks.unknown, index, next); i < next;
           i = FindNextRegister(masks.unknown, i + 1, next)) {
        REXGPU_WARN_ONCE(unknown_write_once_, i, "GPU: Write to unknown register ({:04X} = {:08X})",
                         i, register_file_->values[i]);
      }
      index = next;
    }
    if (index < file_end) {
      WriteRegister(index, memory::load<be_u32>(base + (index - start_index)));
      ++index;
    }
  }
  for (; index < end; ++index) {
    WriteRegister(index, memory::load<be_u32>(base + (index - start_index)));
  }
}

void CommandProcessor::WriteRegisterRangeFromRing(memory::RingBuffer* ring, u32 base,
                                                  u32 num_registers) {
  if (!num_registers) {
    return;
  }
  memory::RingBuffer::ReadRange range =
      ring->BeginRead(static_cast<size_t>(num_registers) * sizeof(u32));
  if (range.first_length != 0) {
    u32 first_count = static_cast<u32>(range.first_length / sizeof(u32));
    WriteRegistersFromMem(base, reinterpret_cast<u32*>(const_cast<u8*>(range.first)), first_count);
    base += first_count;
  }
  if (range.second_length != 0) {
    WriteRegistersFromMem(base, reinterpret_cast<u32*>(const_cast<u8*>(range.second)),
                          static_cast<u32>(range.second_length / sizeof(u32)));
  }
  ring->EndRead(range);
}

void CommandProcessor::WriteALURangeFromRing(memory::RingBuffer* ring, u32 base,
                                             u32 num_registers) {
  WriteRegisterRangeFromRing(ring, base + 0x4000, num_registers);
}

void CommandProcessor::WriteFetchRangeFromRing(memory::RingBuffer* ring, u32 base,
                                               u32 num_registers) {
  WriteRegisterRangeFromRing(ring, base + 0x4800, num_registers);
}

void CommandProcessor::WriteBoolRangeFromRing(memory::RingBuffer* ring, u32 base,
                                              u32 num_registers) {
  WriteRegisterRangeFromRing(ring, base + 0x4900, num_registers);
}

void CommandProcessor::WriteLoopRangeFromRing(memory::RingBuffer* ring, u32 base,
                                              u32 num_registers) {
  WriteRegisterRangeFromRing(ring, base + 0x4908, num_registers);
}

void CommandProcessor::WriteRegisterBlockRangeFromRing(memory::RingBuffer* ring, u32 base,
                                                       u32 num_registers) {
  WriteRegisterRangeFromRing(ring, base + 0x2000, num_registers);
}

void CommandProcessor::WriteALURangeFromMem(u32 start_index, u32* base, u32 num_registers) {
  WriteRegistersFromMem(start_index + 0x4000, base, num_registers);
}

void CommandProcessor::WriteFetchRangeFromMem(u32 start_index, u32* base, u32 num_registers) {
  WriteRegistersFromMem(start_index + 0x4800, base, num_registers);
}

void CommandProcessor::WriteBoolRangeFromMem(u32 start_index, u32* base, u32 num_registers) {
  WriteRegistersFromMem(start_index + 0x4900, base, num_registers);
}

void CommandProcessor::WriteLoopRangeFromMem(u32 start_index, u32* base, u32 num_registers) {
  WriteRegistersFromMem(start_index + 0x4908, base, num_registers);
}

void CommandProcessor::WriteRegisterBlockRangeFromMem(u32 start_index, u32* base,
                                                      u32 num_registers) {
  WriteRegistersFromMem(start_index + 0x2000, base, num_registers);
}

void CommandProcessor::StorePacketDword(u32 address, u32 value) {
  StoreReleaseSwapped(physical_memory_, address, value);
  OnPacketMemoryWrite(address & kPhysicalAddressMask & ~u32(3), sizeof(u32));
}

void CommandProcessor::SyncCoherency() {
  REX_PROFILE_SCOPE("gpu");

  // Volatile because this may be called from the WAIT_REG_MEM loop.
  volatile u32* regs_volatile = register_file_->values;
  auto status_host = std::bit_cast<xenos::reg::COHER_STATUS_HOST>(
      static_cast<u32>(regs_volatile[std::to_underlying(xenos::Register::COHER_STATUS_HOST)]));
  u32 base_host = regs_volatile[std::to_underlying(xenos::Register::COHER_BASE_HOST)];
  u32 size_host = regs_volatile[std::to_underlying(xenos::Register::COHER_SIZE_HOST)];

  if (!status_host.status) {
    return;
  }

  const char* action = "N/A";
  if (status_host.vc_action_ena && status_host.tc_action_ena) {
    action = "VC | TC";
  } else if (status_host.tc_action_ena) {
    action = "TC";
  } else if (status_host.vc_action_ena) {
    action = "VC";
  }

  REXGPU_TRACE("Make {:08X} -> {:08X} ({}b) coherent, action = {}", base_host,
               base_host + size_host, size_host, action);

  // The status clears only once the guest may read the range.
  OnGuestSync(readback::GuestSync::kCoherency);
  if (status_host.vc_action_ena || status_host.tc_action_ena) {
    OnFetchCacheInvalidate();
  }
  regs_volatile[std::to_underlying(xenos::Register::COHER_STATUS_HOST)] = 0;
}

void CommandProcessor::PrepareForWait(bool /*is_memory*/, u32 /*address*/, u32 /*attempt*/) {}

void CommandProcessor::ReturnFromWait(bool /*is_memory*/, u32 /*address*/, u32 /*attempt*/) {}

u32 CommandProcessor::ExecutePrimaryBuffer(u32 read_index, u32 write_index) {
  REX_PROFILE_SCOPE("gpu");

  u8* primary_buffer =
      GetPhysicalForWrite(physical_memory_, primary_buffer_ptr_, primary_buffer_size_);
  if (!primary_buffer) {
    REXGPU_ERROR("primary ring buffer is outside physical memory");
    return write_index;
  }
  memory::RingBuffer reader(primary_buffer, primary_buffer_size_);
  reader.SetReadOffset(read_index * sizeof(u32));
  reader.SetWriteOffset(write_index * sizeof(u32));
  const u32 previous_reader_guest_base = reader_guest_base_;
  reader_guest_base_ = primary_buffer_ptr_;
  const u32 ring_mask = static_cast<u32>(primary_buffer_size_ / sizeof(u32)) - 1;
  primary_reader_ = &reader;
  do {
    primary_packet_start_ = static_cast<u32>(reader.GetReadOffset() / sizeof(u32));
    if (!ExecutePacket(&reader)) {
      REXGPU_ERROR("primary ring buffer failed to execute a packet");
      REX_ASSERT_ALWAYS();
      break;
    }
    // Between packets every dword up to the read offset has been consumed.
    if (read_ptr_writeback_ptr_) {
      const auto index = static_cast<u32>(reader.GetReadOffset() / sizeof(u32));
      if (((index - read_ptr_published_) & ring_mask) >= read_ptr_update_freq_) {
        PublishReadPointer(index);
      }
    }
  } while (reader.GetReadCount() && worker_running_);
  primary_reader_ = nullptr;
  reader_guest_base_ = previous_reader_guest_base;

  OnPrimaryBufferEnd();

  return write_index;
}

void CommandProcessor::ExecuteIndirectBuffer(u32 ptr, u32 count) {
  REX_PROFILE_SCOPE("gpu");

  u8* indirect_buffer = GetPhysicalForWrite(physical_memory_, ptr, count * sizeof(u32));
  if (!indirect_buffer) {
    REXGPU_ERROR("indirect buffer is outside physical memory");
    return;
  }
  memory::RingBuffer reader(indirect_buffer, count * sizeof(u32));
  reader.SetWriteOffset(count * sizeof(u32));
  const u32 previous_reader_guest_base = reader_guest_base_;
  reader_guest_base_ = ptr;
  do {
    if (!ExecutePacket(&reader)) {
      REXGPU_ERROR("indirect buffer failed to execute a packet");
      REX_ASSERT_ALWAYS();
      break;
    }
  } while (reader.GetReadCount() && worker_running_);
  reader_guest_base_ = previous_reader_guest_base;
}

void CommandProcessor::ExecutePacket(u32 ptr, u32 count) {
  u8* packet_buffer = GetPhysicalForWrite(physical_memory_, ptr, count * sizeof(u32));
  if (!packet_buffer) {
    REXGPU_ERROR("ExecutePacket buffer is outside physical memory");
    return;
  }
  memory::RingBuffer reader(packet_buffer, count * sizeof(u32));
  reader.SetWriteOffset(count * sizeof(u32));
  const u32 previous_reader_guest_base = reader_guest_base_;
  reader_guest_base_ = ptr;
  do {
    if (!ExecutePacket(&reader)) {
      REXGPU_ERROR("ExecutePacket failed to execute a packet");
      REX_ASSERT_ALWAYS();
      break;
    }
  } while (reader.GetReadCount() && worker_running_);
  reader_guest_base_ = previous_reader_guest_base;
}

bool CommandProcessor::ExecutePacket(memory::RingBuffer* reader) {
  const u32 packet = reader->ReadAndSwap<u32>();
  const u32 packet_type = packet >> 30;
  if (packet == 0) {
    return true;
  }

  if (packet == 0xCDCDCDCD) {
    REXGPU_WARN("GPU packet is CDCDCDCD, which probably means uninitialized memory was read");
  }

  switch (packet_type) {
    case 0x00:
      return ExecutePacketType0(reader, packet);
    case 0x01:
      return ExecutePacketType1(reader, packet);
    case 0x02:
      return ExecutePacketType2(reader, packet);
    case 0x03:
      return ExecutePacketType3(reader, packet);
    default:
      REX_UNHANDLED_CASE(packet_type);
      return false;
  }
}

bool CommandProcessor::ExecutePacketType0(memory::RingBuffer* reader, u32 packet) {
  u32 count = ((packet >> 16) & 0x3FFF) + 1;
  if (reader->GetReadCount() < count * sizeof(u32)) {
    REXGPU_FAIL(false, "ExecutePacketType0 overflow (read count {:08X}, packet count {:08X})",
                reader->GetReadCount(), count * sizeof(u32));
  }

  u32 base_index = (packet & 0x7FFF);
  u32 write_one_reg = (packet >> 15) & 0x1;
  if (write_one_reg || count == 1) {
    // One register: a range would cost more than the single write.
    for (u32 m = 0; m < count; m++) {
      WriteRegister(base_index, reader->ReadAndSwap<u32>());
    }
  } else {
    // As a range, so that a backend can take a block of shader constants at once.
    WriteRegisterRangeFromRing(reader, base_index, count);
  }

  return true;
}

bool CommandProcessor::ExecutePacketType1(memory::RingBuffer* reader, u32 packet) {
  u32 reg_index_1 = packet & 0x7FF;
  u32 reg_index_2 = (packet >> 11) & 0x7FF;
  u32 reg_data_1 = reader->ReadAndSwap<u32>();
  u32 reg_data_2 = reader->ReadAndSwap<u32>();
  WriteRegister(reg_index_1, reg_data_1);
  WriteRegister(reg_index_2, reg_data_2);
  return true;
}

bool CommandProcessor::ExecutePacketType2([[maybe_unused]] memory::RingBuffer* reader,
                                          [[maybe_unused]] u32 packet) {
  return true;
}

bool CommandProcessor::ExecutePacketType3(memory::RingBuffer* reader, u32 packet) {
  u32 opcode = (packet >> 8) & 0x7F;
  u32 count = ((packet >> 16) & 0x3FFF) + 1;
  auto data_start_offset = reader->GetReadOffset();

  if (reader->GetReadCount() < count * sizeof(u32)) {
    REXGPU_FAIL(false, "ExecutePacketType3 overflow (read count {:08X}, packet count {:08X})",
                reader->GetReadCount(), count * sizeof(u32));
  }

  if (packet & 1) {
    bool any_pass = (bin_select_ & bin_mask_) != 0;
    if (!any_pass || opcode == PM4_XE_SWAP) {
      reader->AdvanceRead(count * sizeof(u32));
      return true;
    }
  }

  bool result = false;
  switch (opcode) {
    case PM4_ME_INIT:
      result = ExecutePacketType3_ME_INIT(reader, packet, count);
      break;
    case PM4_NOP:
      result = ExecutePacketType3_NOP(reader, packet, count);
      break;
    case PM4_INTERRUPT:
      result = ExecutePacketType3_INTERRUPT(reader, packet, count);
      break;
    case PM4_XE_SWAP:
      result = ExecutePacketType3_XE_SWAP(reader, packet, count);
      break;
    case PM4_XE_SET_SCALER:
      result = ExecutePacketType3_XE_SET_SCALER(reader, packet, count);
      break;
    case PM4_INDIRECT_BUFFER:
    case PM4_INDIRECT_BUFFER_PFD:
      result = ExecutePacketType3_INDIRECT_BUFFER(reader, packet, count);
      break;
    case PM4_WAIT_REG_MEM:
      result = ExecutePacketType3_WAIT_REG_MEM(reader, packet, count);
      break;
    case PM4_REG_RMW:
      result = ExecutePacketType3_REG_RMW(reader, packet, count);
      break;
    case PM4_REG_TO_MEM:
      result = ExecutePacketType3_REG_TO_MEM(reader, packet, count);
      break;
    case PM4_MEM_WRITE:
      result = ExecutePacketType3_MEM_WRITE(reader, packet, count);
      break;
    case PM4_COND_WRITE:
      result = ExecutePacketType3_COND_WRITE(reader, packet, count);
      break;
    case PM4_EVENT_WRITE:
      result = ExecutePacketType3_EVENT_WRITE(reader, packet, count);
      break;
    case PM4_EVENT_WRITE_SHD:
    // Cache flush done: the same initiator, address and data layout as SHD.
    case PM4_EVENT_WRITE_CFL:
      result = ExecutePacketType3_EVENT_WRITE_SHD(reader, packet, count);
      break;
    case PM4_EVENT_WRITE_EXT:
      REX_PERF_INC("extent_events");
      result = ExecutePacketType3_EVENT_WRITE_EXT(reader, packet, count);
      break;
    case PM4_EVENT_WRITE_ZPD:
      REX_PERF_INC("zpd_events");
      result = ExecutePacketType3_EVENT_WRITE_ZPD(reader, packet, count);
      break;
    case PM4_DRAW_INDX:
      result = ExecutePacketType3_DRAW_INDX(reader, packet, count);
      break;
    case PM4_DRAW_INDX_2:
      result = ExecutePacketType3_DRAW_INDX_2(reader, packet, count);
      break;
    case PM4_SET_CONSTANT:
      result = ExecutePacketType3_SET_CONSTANT(reader, packet, count);
      break;
    case PM4_SET_CONSTANT2:
      result = ExecutePacketType3_SET_CONSTANT2(reader, packet, count);
      break;
    case PM4_LOAD_ALU_CONSTANT:
      result = ExecutePacketType3_LOAD_ALU_CONSTANT(reader, packet, count);
      break;
    case PM4_SET_SHADER_CONSTANTS:
      result = ExecutePacketType3_SET_SHADER_CONSTANTS(reader, packet, count);
      break;
    case PM4_IM_LOAD:
      result = ExecutePacketType3_IM_LOAD(reader, packet, count);
      break;
    case PM4_IM_LOAD_IMMEDIATE:
      result = ExecutePacketType3_IM_LOAD_IMMEDIATE(reader, packet, count);
      break;
    case PM4_INVALIDATE_STATE:
      result = ExecutePacketType3_INVALIDATE_STATE(reader, packet, count);
      break;
    case PM4_VIZ_QUERY:
      REX_PERF_INC("viz_query_events");
      result = ExecutePacketType3_VIZ_QUERY(reader, packet, count);
      break;

    case PM4_SET_BIN_MASK_LO: {
      u32 value = reader->ReadAndSwap<u32>();
      bin_mask_ = (bin_mask_ & 0xFFFFFFFF00000000ull) | value;
      result = true;
    } break;
    case PM4_SET_BIN_MASK_HI: {
      u32 value = reader->ReadAndSwap<u32>();
      bin_mask_ = (bin_mask_ & 0xFFFFFFFFull) | (static_cast<u64>(value) << 32);
      result = true;
    } break;
    case PM4_SET_BIN_SELECT_LO: {
      u32 value = reader->ReadAndSwap<u32>();
      bin_select_ = (bin_select_ & 0xFFFFFFFF00000000ull) | value;
      result = true;
    } break;
    case PM4_SET_BIN_SELECT_HI: {
      u32 value = reader->ReadAndSwap<u32>();
      bin_select_ = (bin_select_ & 0xFFFFFFFFull) | (static_cast<u64>(value) << 32);
      result = true;
    } break;
    case PM4_SET_BIN_MASK: {
      REX_ASSERT(count == 2);
      u64 val_hi = reader->ReadAndSwap<u32>();
      u64 val_lo = reader->ReadAndSwap<u32>();
      bin_mask_ = (val_hi << 32) | val_lo;
      result = true;
    } break;
    case PM4_SET_BIN_SELECT: {
      REX_ASSERT(count == 2);
      u64 val_hi = reader->ReadAndSwap<u32>();
      u64 val_lo = reader->ReadAndSwap<u32>();
      bin_select_ = (val_hi << 32) | val_lo;
      result = true;
    } break;
    case PM4_CONTEXT_UPDATE: {
      REX_ASSERT(count == 1);
      u32 value = reader->ReadAndSwap<u32>();
      REXGPU_TRACE("GPU context update = {:08X}", value);
      REX_ASSERT(value == 0);
      result = true;
      break;
    }
    case PM4_WAIT_FOR_IDLE: {
      REX_ASSERT(count == 1);
      u32 value = reader->ReadAndSwap<u32>();
      REXGPU_TRACE("GPU wait for idle = {:08X}", value);
      result = true;
      break;
    }
    case PM4_WAIT_REG_EQ:
    case PM4_WAIT_REG_GTE: {
      if (count < 4) {
        reader->AdvanceRead(count * sizeof(u32));
        result = true;
        break;
      }
      u32 poll_reg_addr = reader->ReadAndSwap<u32>() & 0x7FFF;
      u32 ref = reader->ReadAndSwap<u32>();
      u32 mask = reader->ReadAndSwap<u32>();
      u32 wait = reader->ReadAndSwap<u32>() & 0xFFFF;
      reader->AdvanceRead((count - 4) * sizeof(u32));
      // WAIT_REG_MEM's equal and greater or equal functions on a register.
      WaitForRegisterOrMemory(reader, false, poll_reg_addr, opcode == PM4_WAIT_REG_EQ ? 0x3 : 0x5,
                              ref, mask, wait);
      result = true;
      break;
    }
    case PM4_WAIT_IB_PFD_COMPLETE: {
      // Indirect buffers run synchronously, so earlier IB_PFD writes are done.
      reader->AdvanceRead(count * sizeof(u32));
      result = true;
      break;
    }

    default: {
      // Skipped whole, so the packets after it still run.
      u64& logged = unknown_opcodes_logged_[opcode >> 6];
      const u64 bit = u64{1} << (opcode & 63);
      if (!(logged & bit)) {
        logged |= bit;
        REXGPU_WARN("Skipping unimplemented GPU opcode 0x{:02X} with count {}", opcode, count);
      }
      reader->AdvanceRead(count * sizeof(u32));
      result = true;
      break;
    }
  }

  REX_ASSERT(reader->GetReadOffset() ==
             (data_start_offset + (count * sizeof(u32))) % reader->GetCapacity());
  return result;
}

bool CommandProcessor::ExecutePacketType3_ME_INIT(memory::RingBuffer* reader,
                                                  [[maybe_unused]] u32 packet, u32 count) {
  me_bin_.clear();
  for (u32 i = 0; i < count; i++) {
    me_bin_.push_back(reader->ReadAndSwap<u32>());
  }

  return true;
}

bool CommandProcessor::ExecutePacketType3_NOP(memory::RingBuffer* reader,
                                              [[maybe_unused]] u32 packet, u32 count) {
  reader->AdvanceRead(count * sizeof(u32));
  return true;
}

bool CommandProcessor::ExecutePacketType3_INTERRUPT(memory::RingBuffer* reader,
                                                    [[maybe_unused]] u32 packet,
                                                    [[maybe_unused]] u32 count) {
  REX_PROFILE_SCOPE("gpu");

  u32 cpu_mask = reader->ReadAndSwap<u32>();
  AwaitGpuCompletionsBeforeGuestWrite();
  // The handler runs as if all work before the packet is done.
  if (cpu_mask & 0x3F) {
    OnGuestSync(readback::GuestSync::kInterrupt);
  }
  for (int n = 0; n < 6; n++) {
    if (cpu_mask & (1 << n)) {
      if (graphics_system_) {
        graphics_system_->DispatchInterruptCallback(1, n);
      }
    }
  }
  return true;
}

bool CommandProcessor::ExecutePacketType3_XE_SWAP(memory::RingBuffer* reader,
                                                  [[maybe_unused]] u32 packet, u32 count) {
  REX_PROFILE_SCOPE("gpu");

#ifdef REXGLUE_ENABLE_PERF_COUNTERS
  {
    static u64 last_frame_tick = 0;
    u64 now = rex::Clock::GetHostTickCount();
    if (last_frame_tick) {
      u64 freq = rex::Clock::GetHostTickFrequency();
      i64 dt_us = static_cast<i64>((now - last_frame_tick) * 1000000 / freq);
      REX_PERF_SET("frame_time_us", dt_us);
      REX_PERF_SET("fps", freq / (now - last_frame_tick));
    }
    last_frame_tick = now;
  }
#endif
  rex::platform::Profiler::EndFrame();

  u32 magic = reader->ReadAndSwap<memory::FourCCT>();
  REX_ASSERT(magic == kSwapSignature);

  SwapRequest request;
  request.frontbuffer_ptr = reader->ReadAndSwap<u32>();
  request.width = reader->ReadAndSwap<u32>();
  request.height = reader->ReadAndSwap<u32>();
  u32 words_read = 4;
  if (count > words_read) {
    request.color_space = static_cast<xenos::FrontBufferColorSpace>(reader->ReadAndSwap<u32>());
    ++words_read;
  }
  reader->AdvanceRead((count - words_read) * sizeof(u32));

  request.scaler = display_scaler_;

  last_swap_ = request;
  last_swap_fetch_ = register_file_->GetTextureFetch(0);
  IssueSwap(request);
  screen_extent_.OnSwap();
  if (graphics_system_) {
    graphics_system_->NotifySwap();
  }

  // The vblank already advances the counter; a swap is not a hardware event.
  if (!GetXenosSettings().cp_counter_vblank_only.Get()) {
    ++counter_;
  }
  return true;
}

bool CommandProcessor::ExecutePacketType3_XE_SET_SCALER(memory::RingBuffer* reader,
                                                        [[maybe_unused]] u32 packet, u32 count) {
  u32 words_read = 0;
  auto read = [&] { return words_read++ < count ? reader->ReadAndSwap<u32>() : 0; };
  const u32 magic = read();
  DisplayScaler scaler;
  scaler.source_xy = read();
  scaler.source_wh = read();
  scaler.output_wh = read();
  reader->AdvanceRead((count - std::min(words_read, count)) * sizeof(u32));
  if (magic != kScalerSignature || scaler == display_scaler_) {
    return true;
  }
  display_scaler_ = scaler;
  if (last_swap_) {
    const xenos::TextureFetch fetch = register_file_->GetTextureFetch(0);
    auto set_fetch = [&](const xenos::TextureFetch& value) {
      std::memcpy(
          &register_file_->values[std::to_underlying(xenos::Register::SHADER_CONSTANT_FETCH_00_0)],
          &value, sizeof(value));
    };
    set_fetch(last_swap_fetch_);
    last_swap_->scaler = scaler;
    IssueSwap(*last_swap_);
    set_fetch(fetch);
  }
  return true;
}

bool CommandProcessor::ExecutePacketType3_INDIRECT_BUFFER(memory::RingBuffer* reader,
                                                          [[maybe_unused]] u32 packet,
                                                          [[maybe_unused]] u32 count) {
  u32 list_ptr = CPUToGPU(reader->ReadAndSwap<u32>());
  u32 list_length = reader->ReadAndSwap<u32>();
  REX_ASSERT((list_length & ~0xFFFFF) == 0);
  list_length &= 0xFFFFF;
  ExecuteIndirectBuffer(GPUToCPU(list_ptr), list_length);
  return true;
}

bool CommandProcessor::ExecutePacketType3_WAIT_REG_MEM(memory::RingBuffer* reader,
                                                       [[maybe_unused]] u32 packet,
                                                       [[maybe_unused]] u32 count) {
  REX_PROFILE_SCOPE("gpu");

  u32 wait_info = reader->ReadAndSwap<u32>();
  u32 poll_reg_addr = reader->ReadAndSwap<u32>();
  u32 ref = reader->ReadAndSwap<u32>();
  u32 mask = reader->ReadAndSwap<u32>();
  u32 wait = reader->ReadAndSwap<u32>();
  WaitForRegisterOrMemory(reader, (wait_info & 0x10) != 0, poll_reg_addr, wait_info & 0x7, ref,
                          mask, wait);
  return true;
}

void CommandProcessor::WaitForRegisterOrMemory(memory::RingBuffer* reader, bool is_memory,
                                               u32 poll_reg_addr, u32 wait_function, u32 ref,
                                               u32 mask, u32 wait) {
  bool matched = false;
  u32 attempts = 0;
  const auto back_off = [&attempts] {
    constexpr u32 kYields = 16;
    constexpr u32 kLongestSleepMicroseconds = 1000;
    if (attempts < kYields) {
      rex::platform::MaybeYield();
    } else {
      const u32 doublings = std::min<u32>(attempts - kYields, 5);
      rex::platform::SleepFor(
          std::chrono::microseconds(std::min<u32>(kLongestSleepMicroseconds, 50u << doublings)));
    }
    ++attempts;
  };
  do {
    u32 value = 0;
    if (is_memory) {
      value = LoadAcquireSwapped(physical_memory_, poll_reg_addr);
    } else {
      value = ReadRegisterValue(poll_reg_addr);
      if (poll_reg_addr == std::to_underlying(xenos::Register::COHER_STATUS_HOST)) {
        SyncCoherency();
        value = ReadRegisterValue(poll_reg_addr);
      }
    }
    switch (wait_function) {
      case 0x0:
        matched = false;
        break;
      case 0x1:
        matched = (value & mask) < ref;
        break;
      case 0x2:
        matched = (value & mask) <= ref;
        break;
      case 0x3:
        matched = (value & mask) == ref;
        break;
      case 0x4:
        matched = (value & mask) != ref;
        break;
      case 0x5:
        matched = (value & mask) >= ref;
        break;
      case 0x6:
        matched = (value & mask) > ref;
        break;
      case 0x7:
        matched = true;
        break;
      default:
        REX_UNHANDLED_CASE(wait_function);
        break;
    }
    if (!matched) {
      // The guest may wait for ring space before it writes what this packet waits on. A wait in an
      // indirect buffer publishes only up to the primary packet that started the buffer.
      if (attempts == 0 && primary_reader_ != nullptr) {
        PublishReadPointer(reader == primary_reader_
                               ? static_cast<u32>(reader->GetReadOffset() / sizeof(u32))
                               : primary_packet_start_);
      }
      if (HasPendingGpuCompletions()) {
        PollGpuCompletions();
      }
      PrepareForWait(is_memory, poll_reg_addr, attempts);
      back_off();
      if (wait >= 0x100) {
        rex::platform::SyncMemory();
      }
      ReturnFromWait(is_memory, poll_reg_addr, attempts);
      if (!worker_running_) {
        // The packets after the wait rely on what it waited for, so the loops end here.
        return;
      }
    }
  } while (!matched);
}

bool CommandProcessor::ExecutePacketType3_REG_RMW(memory::RingBuffer* reader,
                                                  [[maybe_unused]] u32 packet,
                                                  [[maybe_unused]] u32 count) {
  u32 rmw_info = reader->ReadAndSwap<u32>();
  u32 and_mask = reader->ReadAndSwap<u32>();
  u32 or_mask = reader->ReadAndSwap<u32>();
  u32 value = register_file_->values[rmw_info & 0x1FFF];
  if ((rmw_info >> 31) & 0x1) {
    value &= register_file_->values[and_mask & 0x1FFF];
  } else {
    value &= and_mask;
  }
  if ((rmw_info >> 30) & 0x1) {
    value |= register_file_->values[or_mask & 0x1FFF];
  } else {
    value |= or_mask;
  }
  WriteRegister(rmw_info & 0x1FFF, value);
  return true;
}

bool CommandProcessor::ExecutePacketType3_REG_TO_MEM(memory::RingBuffer* reader,
                                                     [[maybe_unused]] u32 packet,
                                                     [[maybe_unused]] u32 count) {
  u32 reg_addr = reader->ReadAndSwap<u32>();
  u32 mem_addr = reader->ReadAndSwap<u32>();

  u32 reg_val = ReadRegisterValue(reg_addr);

  AwaitGpuCompletionsBeforeGuestWrite();
  StorePacketDword(mem_addr, reg_val);

  return true;
}

bool CommandProcessor::ExecutePacketType3_MEM_WRITE(memory::RingBuffer* reader,
                                                    [[maybe_unused]] u32 packet, u32 count) {
  u32 write_addr = reader->ReadAndSwap<u32>();
  AwaitGpuCompletionsBeforeGuestWrite();
  for (u32 i = 0; i < count - 1; i++) {
    u32 write_data = reader->ReadAndSwap<u32>();
    StorePacketDword(write_addr, write_data);
    write_addr += 4;
  }

  return true;
}

bool CommandProcessor::ExecutePacketType3_COND_WRITE(memory::RingBuffer* reader,
                                                     [[maybe_unused]] u32 packet,
                                                     [[maybe_unused]] u32 count) {
  u32 wait_info = reader->ReadAndSwap<u32>();
  u32 poll_reg_addr = reader->ReadAndSwap<u32>();
  u32 ref = reader->ReadAndSwap<u32>();
  u32 mask = reader->ReadAndSwap<u32>();
  u32 write_reg_addr = reader->ReadAndSwap<u32>();
  u32 write_data = reader->ReadAndSwap<u32>();
  u32 value;
  if (wait_info & 0x10) {
    value = LoadAcquireSwapped(physical_memory_, poll_reg_addr);
  } else {
    value = ReadRegisterValue(poll_reg_addr);
  }
  bool matched = false;
  const u32 wait_function = wait_info & 0x7;
  switch (wait_function) {
    case 0x0:
      matched = false;
      break;
    case 0x1:
      matched = (value & mask) < ref;
      break;
    case 0x2:
      matched = (value & mask) <= ref;
      break;
    case 0x3:
      matched = (value & mask) == ref;
      break;
    case 0x4:
      matched = (value & mask) != ref;
      break;
    case 0x5:
      matched = (value & mask) >= ref;
      break;
    case 0x6:
      matched = (value & mask) > ref;
      break;
    case 0x7:
      matched = true;
      break;
    default:
      REX_UNHANDLED_CASE(wait_function);
      break;
  }
  if (matched) {
    if (wait_info & 0x100) {
      AwaitGpuCompletionsBeforeGuestWrite();
      StorePacketDword(write_reg_addr, write_data);
    } else {
      WriteRegister(write_reg_addr, write_data);
    }
  }
  return true;
}

bool CommandProcessor::ExecutePacketType3_EVENT_WRITE(memory::RingBuffer* reader,
                                                      [[maybe_unused]] u32 packet, u32 count) {
  u32 initiator = reader->ReadAndSwap<u32>();
  WriteRegister(std::to_underlying(xenos::Register::VGT_EVENT_INITIATOR), initiator & 0x3F);
  OnEventInitiator(initiator & 0x3F);
  if (count == 1) {
  } else {
    REX_ASSERT_ALWAYS();
    reader->AdvanceRead((count - 1) * sizeof(u32));
  }
  return true;
}

bool CommandProcessor::ExecutePacketType3_EVENT_WRITE_SHD(memory::RingBuffer* reader,
                                                          [[maybe_unused]] u32 packet,
                                                          [[maybe_unused]] u32 count) {
  u32 initiator = reader->ReadAndSwap<u32>();
  u32 address = reader->ReadAndSwap<u32>();
  u32 value = reader->ReadAndSwap<u32>();

  WriteRegister(std::to_underlying(xenos::Register::VGT_EVENT_INITIATOR), initiator & 0x3F);
  OnEventInitiator(initiator & 0x3F);
  u32 data_value;
  if ((initiator >> 31) & 0x1) {
    data_value = counter_;
  } else {
    data_value = value;
  }
  AwaitGpuCompletionsBeforeGuestWrite();
  // The guest takes the stored value as all work before it being done.
  OnGuestSync(readback::GuestSync::kFence);
  StorePacketDword(address, data_value);
  return true;
}

bool CommandProcessor::ExecutePacketType3_EVENT_WRITE_EXT(memory::RingBuffer* reader,
                                                          [[maybe_unused]] u32 packet,
                                                          [[maybe_unused]] u32 count) {
  u32 initiator = reader->ReadAndSwap<u32>();
  u32 address = reader->ReadAndSwap<u32>();
  WriteRegister(std::to_underlying(xenos::Register::VGT_EVENT_INITIATOR), initiator & 0x3F);

  const ScreenExtentReport extents =
      screen_extent_.Report(GetXenosSettings().screen_extent_init_empty.Get(),
                            GetXenosSettings().screen_extent_draw_bounds.Get());
  screen_extent_.OnReport();
  AwaitGpuCompletionsBeforeGuestWrite();
  // GPU_SCREENEXTENT words, swapped by the packet's GPUENDIAN (D3D uses k8in16).
  WarnIfStoreFailed(StoreReleaseWordsWithEndian(physical_memory_, address, extents),
                    address & ~u32(3));
  OnPacketMemoryWrite(address & kPhysicalAddressMask & ~u32(3), sizeof(extents));
  return true;
}

void CommandProcessor::WriteSampleCounts(xenos::DepthSampleCounts& counts, u32 samples) {
  counts.Total_A = samples;
  counts.Total_B = 0;
  counts.StencilFail_A = 0;
  counts.StencilFail_B = 0;
  counts.ZFail_B.Store(0, std::memory_order_release);
  counts.ZFail_A.Store(0, std::memory_order_release);
  counts.ZPass_B.Store(0, std::memory_order_release);
  counts.ZPass_A.Store(samples, std::memory_order_release);
}

void CommandProcessor::WriteFakeSampleCounts(xenos::DepthSampleCounts& counts, bool is_end) const {
  auto fake_sample_count = GetXenosSettings().query_occlusion_fake_sample_count.Get();
  if (fake_sample_count < 0) {
    return;
  }
  WriteSampleCounts(counts, is_end ? static_cast<u32>(fake_sample_count) : 0);
}

xenos::DepthSampleCounts* CommandProcessor::ReadZpdEvent(memory::RingBuffer* reader, u32 count,
                                                         u32& address_out) {
  REX_ASSERT(count == 1);
  u32 initiator = reader->ReadAndSwap<u32>();
  WriteRegister(std::to_underlying(xenos::Register::VGT_EVENT_INITIATOR), initiator & 0x3F);
  address_out = register_file_->values[std::to_underlying(xenos::Register::RB_SAMPLE_COUNT_ADDR)];
  return GetPhysicalForWrite<xenos::DepthSampleCounts>(physical_memory_, address_out,
                                                       sizeof(xenos::DepthSampleCounts));
}

bool CommandProcessor::ExecutePacketType3_EVENT_WRITE_ZPD(memory::RingBuffer* reader,
                                                          [[maybe_unused]] u32 packet, u32 count) {
  REX_ASSERT(count == 1);
  u32 initiator = reader->ReadAndSwap<u32>();
  WriteRegister(std::to_underlying(xenos::Register::VGT_EVENT_INITIATOR), initiator & 0x3F);

  auto fake_sample_count = GetXenosSettings().query_occlusion_fake_sample_count.Get();
  if (fake_sample_count >= 0) {
    auto* sample_counts = GetPhysicalForWrite<DepthSampleCounts>(
        physical_memory_,
        register_file_->values[std::to_underlying(xenos::Register::RB_SAMPLE_COUNT_ADDR)],
        sizeof(DepthSampleCounts));
    if (!sample_counts) {
      return true;
    }
    // D3D writes 0xFFFFFEED to these locations only on D3DISSUE_END to mark a finished query.
    bool is_end_via_z_pass =
        sample_counts->ZPass_A == kQueryFinished || sample_counts->ZPass_B == kQueryFinished;
    // Older D3D versions check ZFail.
    bool is_end_via_z_fail =
        sample_counts->ZFail_A == kQueryFinished || sample_counts->ZFail_B == kQueryFinished;
    WriteSampleCounts(*sample_counts, is_end_via_z_pass || is_end_via_z_fail
                                          ? static_cast<u32>(fake_sample_count)
                                          : 0);
  }

  return true;
}

class CommandProcessor::VizHost {
 public:
  explicit VizHost(CommandProcessor& command_processor) : cp_(command_processor) {}
  bool OpenSurvey(u32 id) { return cp_.OpenVizSurvey(id); }
  bool CloseSurvey(u32 id, bool keep) { return cp_.CloseVizSurvey(id, keep); }

 private:
  CommandProcessor& cp_;
};

void CommandProcessor::InterruptVizSurvey() {
  if (viz_tracker_.IsMeasuring()) {
    VizHost host(*this);
    viz_tracker_.Interrupt(host);
  }
}

bool CommandProcessor::UpdateVizPredication() {
  const bool enabled = GetXenosSettings().viz_predication.Get() && IsVizPredicationAvailable();
  if (enabled != viz_predication_) {
    // Applied on the command processor thread; every ID starts visible.
    InterruptVizSurvey();
    viz_tracker_.Reset();
    viz_predication_ = enabled;
  }
  return enabled;
}

void CommandProcessor::DropVizDraw() {
  if (UpdateVizPredication()) {
    auto viz_query = register_file_->Get<xenos::reg::PA_SC_VIZ_QUERY>();
    viz_tracker_.OnDroppedDraw(viz_query.viz_query_ena, viz_query.viz_query_id);
  }
}

bool CommandProcessor::IsDrawInputWrittenByGPU(const Shader& vertex_shader) const {
  const auto initiator = register_file_->Get<xenos::reg::VGT_DRAW_INITIATOR>();
  if (initiator.source_select == xenos::SourceSelect::kDMA) {
    const u32 index_size =
        initiator.index_size == xenos::IndexFormat::kInt16 ? sizeof(u16) : sizeof(u32);
    if (IsWrittenByGPU({(*register_file_)[xenos::Register::VGT_DMA_BASE],
                        initiator.num_indices * index_size})) {
      return true;
    }
  }
  return std::ranges::any_of(
      vertex_shader.GetVertexBindings(), [this](const Shader::VertexBinding& binding) {
        const xenos::VertexFetch fetch = register_file_->GetVertexFetch(binding.fetch_constant);
        return IsWrittenByGPU({u32{fetch.address} << 2, u32{fetch.size} << 2});
      });
}

void CommandProcessor::NoteScreenExtentDraw() {
  if (!register_file_->Get<xenos::reg::VGT_DRAW_INITIATOR>().num_indices) {
    return;
  }
  if (!screen_extent_estimator_) {
    screen_extent_estimator_ =
        std::make_unique<ScreenExtentEstimator>(*register_file_, physical_memory_);
  }
  // The CPU cannot see what the GPU wrote.
  const Shader* vertex_shader = active_vertex_shader_;
  if (vertex_shader &&
      (!vertex_shader->IsUcodeAnalyzed() || IsDrawInputWrittenByGPU(*vertex_shader))) {
    vertex_shader = nullptr;
  }
  screen_extent_.OnDraw(screen_extent_estimator_->Estimate(
      vertex_shader, GetXenosSettings().point_size_by_export_mode.Get(),
      screen_extent_.GetInstructionsLeft()));
}

bool CommandProcessor::ExecutePacketType3Draw(memory::RingBuffer* reader,
                                              [[maybe_unused]] u32 packet, const char* opcode_name,
                                              u32 viz_query_condition, u32 count_remaining) {
  last_swap_.reset();
  REX_ASSERT(count_remaining != 0);
  if (!count_remaining) {
    DropVizDraw();
    REXGPU_FAIL(false, "{} packet is too small to read VGT_DRAW_INITIATOR", opcode_name);
  }
  xenos::reg::VGT_DRAW_INITIATOR vgt_draw_initiator;
  vgt_draw_initiator.value = reader->ReadAndSwap<u32>();
  --count_remaining;
  WriteRegister(std::to_underlying(xenos::Register::VGT_DRAW_INITIATOR), vgt_draw_initiator.value);
  const bool measure_screen_extent =
      screen_extent_.IsMeasuring() && GetXenosSettings().screen_extent_draw_bounds.Get();
  if (!measure_screen_extent && vgt_draw_initiator.num_indices) {
    screen_extent_.OnDraw();
  }

  bool draw_succeeded = true;
  bool is_indexed = false;
  IndexBuffer index_buffer_info;
  const u32 vgt_dma_base_before = (*register_file_)[xenos::Register::VGT_DMA_BASE];
  const u32 vgt_dma_size_before = (*register_file_)[xenos::Register::VGT_DMA_SIZE];
  switch (vgt_draw_initiator.source_select) {
    case xenos::SourceSelect::kDMA: {
      is_indexed = true;

      // Check bounds separately so a single missing value skips 1 word, not 2.
      REX_ASSERT(count_remaining != 0);
      if (!count_remaining) {
        DropVizDraw();
        REXGPU_FAIL(false, "{} packet is too small to read VGT_DMA_BASE", opcode_name);
      }
      u32 vgt_dma_base = reader->ReadAndSwap<u32>();
      --count_remaining;
      WriteRegister(std::to_underlying(xenos::Register::VGT_DMA_BASE), vgt_dma_base);
      xenos::reg::VGT_DMA_SIZE vgt_dma_size;
      REX_ASSERT(count_remaining != 0);
      if (!count_remaining) {
        DropVizDraw();
        REXGPU_FAIL(false, "{} packet is too small to read VGT_DMA_SIZE", opcode_name);
      }
      vgt_dma_size.value = reader->ReadAndSwap<u32>();
      --count_remaining;
      WriteRegister(std::to_underlying(xenos::Register::VGT_DMA_SIZE), vgt_dma_size.value);

      u32 index_size_bytes =
          vgt_draw_initiator.index_size == xenos::IndexFormat::kInt16 ? sizeof(u16) : sizeof(u32);
      index_buffer_info.guest_base = vgt_dma_base & ~(index_size_bytes - 1);
      index_buffer_info.endianness = vgt_dma_size.swap_mode;
      index_buffer_info.format = vgt_draw_initiator.index_size;
      // In 16 bit units with both formats.
      index_buffer_info.length = static_cast<size_t>(vgt_dma_size.num_words) * sizeof(u16);
      index_buffer_info.count = vgt_draw_initiator.num_indices;
    } break;
    case xenos::SourceSelect::kImmediate: {
      // The indices follow in the packet, with the first 16 bit one in the low half of its dword,
      // and are read from the buffer the packet is in.
      const size_t read_offset = reader->GetReadOffset();
      const size_t packet_bytes = static_cast<size_t>(count_remaining) * sizeof(u32);
      if (read_offset + packet_bytes > reader->GetCapacity()) {
        REXGPU_WARN("{}: immediate vertex indices wrap around the ring buffer, dropping the draw",
                    opcode_name);
        draw_succeeded = false;
        break;
      }
      is_indexed = true;
      index_buffer_info.guest_base = reader_guest_base_ + static_cast<u32>(read_offset);
      index_buffer_info.endianness = xenos::Endian::k8in32;
      index_buffer_info.format = vgt_draw_initiator.index_size;
      index_buffer_info.length =
          std::min(packet_bytes,
                   rex::RoundUpPow2(static_cast<size_t>(vgt_draw_initiator.num_indices) *
                                        (vgt_draw_initiator.index_size == xenos::IndexFormat::kInt16
                                             ? sizeof(u16)
                                             : sizeof(u32)),
                                    sizeof(u32)));
      index_buffer_info.count = vgt_draw_initiator.num_indices;

      // The draw is one with this index buffer.
      xenos::reg::VGT_DRAW_INITIATOR dma_draw_initiator = vgt_draw_initiator;
      dma_draw_initiator.source_select = xenos::SourceSelect::kDMA;
      xenos::reg::VGT_DMA_SIZE dma_size{};
      dma_size.num_words = static_cast<u32>(index_buffer_info.length / sizeof(u16));
      dma_size.swap_mode = index_buffer_info.endianness;
      (*register_file_)[xenos::Register::VGT_DRAW_INITIATOR] = dma_draw_initiator.value;
      (*register_file_)[xenos::Register::VGT_DMA_BASE] = index_buffer_info.guest_base;
      (*register_file_)[xenos::Register::VGT_DMA_SIZE] = dma_size.value;
    } break;
    case xenos::SourceSelect::kAutoIndex: {
      index_buffer_info.guest_base = 0;
      index_buffer_info.length = 0;
    } break;
    default: {
      draw_succeeded = false;
      REX_UNHANDLED_CASE(vgt_draw_initiator.source_select);
    } break;
  }

  reader->AdvanceRead(count_remaining * sizeof(u32));

  if (draw_succeeded) {
    auto viz_query = register_file_->Get<xenos::reg::PA_SC_VIZ_QUERY>();
    VizQueryTracker::DrawRole viz_role = VizQueryTracker::DrawRole::kNone;
    bool issue;
    if (UpdateVizPredication()) {
      viz_role = viz_tracker_.ClassifyDraw(viz_query.viz_query_ena, viz_query.viz_query_id,
                                           viz_query.kill_pix_post_hi_z);
      issue = viz_role != VizQueryTracker::DrawRole::kSkip;
    } else {
      issue = !(viz_query.viz_query_ena && viz_query.kill_pix_post_hi_z);
    }
    if (issue) {
      bool major_mode_explicit =
          xenos::IsMajorModeExplicit(vgt_draw_initiator.major_mode, vgt_draw_initiator.prim_type);
      const bool viz_survey_draw = viz_role == VizQueryTracker::DrawRole::kSurveyed ||
                                   viz_role == VizQueryTracker::DrawRole::kSurveyOnly;
      if (viz_predication_) {
        viz_draw_predicate_ = viz_tracker_.PredicateFor(
            viz_query_condition, GetVizTokenLayout(vgt_draw_initiator.source_select));
        viz_draw_recorded_ = false;
      }
      u32* const modecontrol =
          &register_file_->values[std::to_underlying(xenos::Register::RB_MODECONTROL)];
      u32* const depthcontrol =
          &register_file_->values[std::to_underlying(xenos::Register::RB_DEPTHCONTROL)];
      const u32 saved_modecontrol = *modecontrol;
      const u32 saved_depthcontrol = *depthcontrol;
      if (viz_role == VizQueryTracker::DrawRole::kSurveyOnly) {
        // Only the survey sees it, as pixels are killed after hierarchical Z.
        const VizSurveyOnlyRegisters survey_only =
            MakeVizSurveyOnlyRegisters(register_file_->Get<xenos::reg::RB_MODECONTROL>(),
                                       register_file_->Get<xenos::reg::RB_DEPTHCONTROL>());
        *modecontrol = survey_only.rb_modecontrol;
        *depthcontrol = survey_only.rb_depthcontrol;
      }
      draw_succeeded = IssueDraw(vgt_draw_initiator.prim_type, vgt_draw_initiator.num_indices,
                                 is_indexed ? &index_buffer_info : nullptr, major_mode_explicit);
      if (viz_role == VizQueryTracker::DrawRole::kSurveyOnly) {
        *modecontrol = saved_modecontrol;
        *depthcontrol = saved_depthcontrol;
      }
      if (viz_survey_draw) {
        viz_tracker_.OnSurveyDraw(draw_succeeded && viz_draw_recorded_);
      }
      viz_draw_predicate_ = kNoVizPredicate;
      if (!draw_succeeded) {
        auto vgt_output_path_cntl = register_file_->Get<xenos::reg::VGT_OUTPUT_PATH_CNTL>();
        auto vgt_hos_cntl = register_file_->Get<xenos::reg::VGT_HOS_CNTL>();
        auto rb_modecontrol = register_file_->Get<xenos::reg::RB_MODECONTROL>();
        REXGPU_ERROR(
            "{}({}, {}, {}) failed in the driver "
            "(major_mode={}, explicit_major={}, path_select={}, tess_mode={}, edram_mode={})",
            opcode_name, static_cast<u32>(vgt_draw_initiator.num_indices),
            static_cast<u32>(vgt_draw_initiator.prim_type),
            static_cast<u32>(vgt_draw_initiator.source_select),
            static_cast<u32>(vgt_draw_initiator.major_mode), static_cast<u32>(major_mode_explicit),
            static_cast<u32>(vgt_output_path_cntl.path_select),
            static_cast<u32>(vgt_hos_cntl.tess_mode), static_cast<u32>(rb_modecontrol.edram_mode));
      }
    }
  } else {
    DropVizDraw();
  }
  // After the draw, whose vertex shader the backend analyzed.
  if (measure_screen_extent) {
    NoteScreenExtentDraw();
  }
  if (vgt_draw_initiator.source_select == xenos::SourceSelect::kImmediate) {
    (*register_file_)[xenos::Register::VGT_DRAW_INITIATOR] = vgt_draw_initiator.value;
    (*register_file_)[xenos::Register::VGT_DMA_BASE] = vgt_dma_base_before;
    (*register_file_)[xenos::Register::VGT_DMA_SIZE] = vgt_dma_size_before;
  }

  // Keep processing after a skipped draw, as ending the buffer early breaks the title more often.
  return true;
}

bool CommandProcessor::ExecutePacketType3_DRAW_INDX(memory::RingBuffer* reader, u32 packet,
                                                    u32 count) {
  u32 count_remaining = count;
  REX_ASSERT(count_remaining != 0);
  if (!count_remaining) {
    DropVizDraw();
    REXGPU_FAIL(false, "PM4_DRAW_INDX packet is too small to read the viz query token");
  }
  u32 viz_query_condition = reader->ReadAndSwap<u32>();
  --count_remaining;
  return ExecutePacketType3Draw(reader, packet, "PM4_DRAW_INDX", viz_query_condition,
                                count_remaining);
}

bool CommandProcessor::ExecutePacketType3_DRAW_INDX_2(memory::RingBuffer* reader, u32 packet,
                                                      u32 count) {
  return ExecutePacketType3Draw(reader, packet, "PM4_DRAW_INDX_2", 0, count);
}

bool CommandProcessor::ExecutePacketType3_SET_CONSTANT(memory::RingBuffer* reader,
                                                       [[maybe_unused]] u32 packet, u32 count) {
  u32 offset_type = reader->ReadAndSwap<u32>();
  u32 index = offset_type & 0x7FF;
  u32 type = (offset_type >> 16) & 0xFF;
  u32 count_registers = count - 1;
  switch (type) {
    case 0:
      WriteALURangeFromRing(reader, index, count_registers);
      break;
    case 1:
      WriteFetchRangeFromRing(reader, index, count_registers);
      break;
    case 2:
      WriteBoolRangeFromRing(reader, index, count_registers);
      break;
    case 3:
      WriteLoopRangeFromRing(reader, index, count_registers);
      break;
    case 4:
      WriteRegisterBlockRangeFromRing(reader, index, count_registers);
      break;
    default:
      REX_ASSERT_ALWAYS();
      reader->AdvanceRead((count - 1) * sizeof(u32));
      return true;
  }
  return true;
}

bool CommandProcessor::ExecutePacketType3_SET_CONSTANT2(memory::RingBuffer* reader,
                                                        [[maybe_unused]] u32 packet, u32 count) {
  u32 offset_type = reader->ReadAndSwap<u32>();
  u32 index = offset_type & 0xFFFF;
  WriteRegisterRangeFromRing(reader, index, count - 1);
  return true;
}

bool CommandProcessor::ExecutePacketType3_LOAD_ALU_CONSTANT(memory::RingBuffer* reader,
                                                            [[maybe_unused]] u32 packet,
                                                            [[maybe_unused]] u32 count) {
  u32 address = reader->ReadAndSwap<u32>();
  address &= 0x3FFFFFFF;
  u32 offset_type = reader->ReadAndSwap<u32>();
  u32 index = offset_type & 0x7FF;
  u32 size_dwords = reader->ReadAndSwap<u32>();
  size_dwords &= 0xFFF;
  u32 type = (offset_type >> 16) & 0xFF;
  u32* xlat_address =
      GetPhysicalForWrite<u32>(physical_memory_, address, size_dwords * sizeof(u32));
  if (!xlat_address) {
    return true;
  }
  switch (type) {
    case 0:
      WriteALURangeFromMem(index, xlat_address, size_dwords);
      break;
    case 1:
      WriteFetchRangeFromMem(index, xlat_address, size_dwords);
      break;
    case 2:
      WriteBoolRangeFromMem(index, xlat_address, size_dwords);
      break;
    case 3:
      WriteLoopRangeFromMem(index, xlat_address, size_dwords);
      break;
    case 4:
      WriteRegisterBlockRangeFromMem(index, xlat_address, size_dwords);
      break;
    default:
      REX_ASSERT_ALWAYS();
      return true;
  }
  return true;
}

bool CommandProcessor::ExecutePacketType3_SET_SHADER_CONSTANTS(memory::RingBuffer* reader,
                                                               [[maybe_unused]] u32 packet,
                                                               u32 count) {
  u32 offset_type = reader->ReadAndSwap<u32>();
  u32 index = offset_type & 0xFFFF;
  WriteRegisterRangeFromRing(reader, index, count - 1);
  return true;
}

bool CommandProcessor::ExecutePacketType3_IM_LOAD(memory::RingBuffer* reader,
                                                  [[maybe_unused]] u32 packet,
                                                  [[maybe_unused]] u32 count) {
  REX_PROFILE_SCOPE("gpu");

  u32 addr_type = reader->ReadAndSwap<u32>();
  auto shader_type = static_cast<xenos::ShaderType>(addr_type & 0x3);
  u32 addr = addr_type & ~0x3;
  u32 start_size = reader->ReadAndSwap<u32>();
  u32 start = start_size >> 16;
  u32 size_dwords = start_size & 0xFFFF;
  REX_ASSERT(start == 0);

  const u32* shader_ucode =
      GetPhysicalForRead<u32>(physical_memory_, addr, size_dwords * sizeof(u32));
  if (!shader_ucode) {
    return true;
  }
  auto shader = LoadShader(shader_type, addr, shader_ucode, size_dwords);
  switch (shader_type) {
    case xenos::ShaderType::kVertex:
      active_vertex_shader_ = shader;
      break;
    case xenos::ShaderType::kPixel:
      active_pixel_shader_ = shader;
      break;
    default:
      REX_UNHANDLED_CASE(shader_type);
      return false;
  }
  return true;
}

bool CommandProcessor::ExecutePacketType3_IM_LOAD_IMMEDIATE(memory::RingBuffer* reader,
                                                            [[maybe_unused]] u32 packet,
                                                            u32 count) {
  REX_PROFILE_SCOPE("gpu");

  u32 dword0 = reader->ReadAndSwap<u32>();
  u32 dword1 = reader->ReadAndSwap<u32>();
  auto shader_type = static_cast<xenos::ShaderType>(dword0);
  u32 start_size = dword1;
  u32 start = start_size >> 16;
  u32 size_dwords = start_size & 0xFFFF;
  REX_ASSERT(start == 0);
  REX_ASSERT(reader->GetReadCount() >= size_dwords * 4);
  REX_ASSERT(count - 2 >= size_dwords);
  auto shader = LoadShader(shader_type, static_cast<u32>(reader->GetReadPtr()),
                           reinterpret_cast<u32*>(reader->GetBuffer() + reader->GetReadOffset()),
                           size_dwords);
  switch (shader_type) {
    case xenos::ShaderType::kVertex:
      active_vertex_shader_ = shader;
      break;
    case xenos::ShaderType::kPixel:
      active_pixel_shader_ = shader;
      break;
    default:
      REX_UNHANDLED_CASE(shader_type);
      return false;
  }
  reader->AdvanceRead(size_dwords * sizeof(u32));
  return true;
}

bool CommandProcessor::ExecutePacketType3_INVALIDATE_STATE(memory::RingBuffer* reader,
                                                           [[maybe_unused]] u32 packet,
                                                           [[maybe_unused]] u32 count) {
  reader->ReadAndSwap<u32>();
  return true;
}

bool CommandProcessor::ExecutePacketType3_VIZ_QUERY(memory::RingBuffer* reader,
                                                    [[maybe_unused]] u32 packet, u32 count) {
  REX_ASSERT(count == 1);

  u32 dword0 = reader->ReadAndSwap<u32>();

  u32 id = dword0 & 0x3F;
  u32 end = dword0 & 0x100;
  if (!end) {
    WriteRegister(std::to_underlying(xenos::Register::VGT_EVENT_INITIATOR), VIZQUERY_START);
    REXGPU_TRACE("Begin viz query ID {:02X}", id);
    if (UpdateVizPredication()) {
      VizHost host(*this);
      viz_tracker_.OnBegin(host, id, !IsZpdHostQueryOpen());
    }
  } else {
    WriteRegister(std::to_underlying(xenos::Register::VGT_EVENT_INITIATOR), VIZQUERY_END);
    REXGPU_TRACE("End viz query ID {:02X}", id);
    if (UpdateVizPredication()) {
      VizHost host(*this);
      viz_tracker_.OnEnd(host, id);
    }
    // The register keeps reading visible; the host result stays on the GPU.
    SetVizQueryStatusBit(
        register_file_->values[std::to_underlying(xenos::Register::PA_SC_VIZ_QUERY_STATUS_0)],
        register_file_->values[std::to_underlying(xenos::Register::PA_SC_VIZ_QUERY_STATUS_1)], id);
  }

  return true;
}

}  // namespace rex::gpu
