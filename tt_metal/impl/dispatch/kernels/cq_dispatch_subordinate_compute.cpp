// SPDX-FileCopyrightText: © 2026 Tenstorrent USA, Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "api/compute/compute_kernel_api.h"
#include "hostdev/realtime_profiler_msgs.h"
#include "tt_metal/impl/dispatch/kernels/realtime_profiler.hpp"

#if defined(COMPILE_FOR_TRISC) && COMPILE_FOR_TRISC == 0

// Stream register definitions
#define NOC_OVERLAY_START_ADDR 0xFFB40000
#define NOC_STREAM_REG_SPACE_SIZE 0x1000
#define STREAM_REG_ADDR(stream_id, reg_id) \
    ((NOC_OVERLAY_START_ADDR) + (((uint32_t)(stream_id)) * (NOC_STREAM_REG_SPACE_SIZE)) + (((uint32_t)(reg_id)) << 2))

// For Blackhole: STREAM_REMOTE_DEST_BUF_SPACE_AVAILABLE_REG_INDEX = 297
// For Wormhole: STREAM_REMOTE_DEST_BUF_SPACE_AVAILABLE_REG_INDEX = 64
#if defined(ARCH_BLACKHOLE)
#define STREAM_REMOTE_DEST_BUF_SPACE_AVAILABLE_REG_INDEX 297
#else
#define STREAM_REMOTE_DEST_BUF_SPACE_AVAILABLE_REG_INDEX 64
#endif

// Compile-time args from host (set in dispatch_s.cpp)
constexpr uint32_t first_stream_index = FIRST_STREAM_INDEX;
constexpr uint32_t num_streams_to_monitor = NUM_STREAMS_TO_MONITOR;

static void realtime_profiler() {
    // Dispatch-core-local L1 region carved by DispatchMemMap (CommandQueueDeviceAddrType::
    // REALTIME_PROFILER_MSG). Address is supplied by host via the REALTIME_PROFILER_MSG_ADDR
    // compile-time define; mirrors cq_dispatch.cpp / cq_dispatch_subordinate.cpp on the same core.
    volatile tt_l1_ptr realtime_profiler_msg_t* rt_profiler_msg =
        reinterpret_cast<volatile tt_l1_ptr realtime_profiler_msg_t*>(REALTIME_PROFILER_MSG_ADDR);

    // Clear stale RT-profiler carve-out state left in L1 from prior runs.
    rt_profiler_msg->realtime_profiler_core_noc_xy = 0;
    rt_profiler_msg->realtime_profiler_remote_state_addr = 0;
    rt_profiler_msg->realtime_profiler_state = REALTIME_PROFILER_STATE_IDLE;

    // Wait until host explicitly enables RT profiler, or terminate if RT is not used.
    while (rt_profiler_msg->realtime_profiler_core_noc_xy == 0) {
        if (rt_profiler_msg->realtime_profiler_state == REALTIME_PROFILER_STATE_TERMINATE) {
            return;
        }
    }

    if (rt_profiler_msg->realtime_profiler_state == REALTIME_PROFILER_STATE_TERMINATE) {
        rt_profiler_msg->realtime_profiler_state = REALTIME_PROFILER_STATE_IDLE;
    }

    uint32_t last_counts[num_streams_to_monitor];
    for (uint32_t i = 0; i < num_streams_to_monitor; i++) {
        uint32_t stream_id = first_stream_index + i;
        volatile uint32_t* stream_reg =
            (volatile uint32_t*)STREAM_REG_ADDR(stream_id, STREAM_REMOTE_DEST_BUF_SPACE_AVAILABLE_REG_INDEX);
        last_counts[i] = *stream_reg;
    }

    while (rt_profiler_msg->realtime_profiler_state != REALTIME_PROFILER_STATE_TERMINATE) {
        for (uint32_t i = 0; i < num_streams_to_monitor; i++) {
            uint32_t stream_id = first_stream_index + i;
            volatile uint32_t* stream_reg =
                (volatile uint32_t*)STREAM_REG_ADDR(stream_id, STREAM_REMOTE_DEST_BUF_SPACE_AVAILABLE_REG_INDEX);

            uint32_t current_count = *stream_reg;
            if (current_count != last_counts[i]) {
                DeviceZoneScopedN("TRISC0-record-end-ts");
                last_counts[i] = current_count;
                record_realtime_timestamp(rt_profiler_msg, false);
            }
        }
    }
}
#endif

// #if 0
#define COMPILE_FOR_TRISC 1  // todo: remove, just for not greying out section since vs code settings aren't working
#if defined(COMPILE_FOR_TRISC) && COMPILE_FOR_TRISC == 1

#include "tt_metal/impl/dispatch/kernels/telemetry.hpp"

constexpr uint32_t first_stream_index = FIRST_STREAM_INDEX;
constexpr uint32_t dispatch_telemetry_base = DISPATCH_TELEMETRY_ADDR;

// Exact addresses so all of telemetry isn't rewritten, i dont think this is needed though.
constexpr uint32_t dispatch_telemetry_current_timestamp_addr =
    dispatch_telemetry_base + offsetof(DispatchCoreTelemetry, current_timestamp);
constexpr uint32_t dispatch_telemetry_last_work_launch_timestamp_addr =
    dispatch_telemetry_base + offsetof(DispatchCoreTelemetry, last_work_launch_timestamp);
constexpr uint32_t dispatch_telemetry_running_work_timestamp_addr =
    dispatch_telemetry_base + offsetof(DispatchCoreTelemetry, running_work_timestamp);
constexpr uint32_t dispatch_telemetry_is_sub_device_working_addr =
    dispatch_telemetry_base + offsetof(DispatchCoreTelemetry, sub_device_working);

// TODO: move to cq_common.hpp, and verify these indicies
// Wall clock register indices — registers are 8 bytes apart
// (RISCV_DEBUG_REG_WALL_CLOCK_L (0x1F0), RISCV_DEBUG_REG_WALL_CLOCK_H (0x1F8)),
// so the uint32_t array stride is 2, not 1.
constexpr uint32_t WALL_CLOCK_LOW_INDEX = 0;
constexpr uint32_t WALL_CLOCK_HIGH_INDEX = 2;

FORCE_INLINE uint64_t get_current_wall_time() {
    volatile tt_reg_ptr uint32_t* p_reg = reinterpret_cast<volatile tt_reg_ptr uint32_t*>(RISCV_DEBUG_REG_WALL_CLOCK_L);
    return ((uint64_t)p_reg[WALL_CLOCK_HIGH_INDEX] << 32) | p_reg[WALL_CLOCK_LOW_INDEX];
}

static void dispatch_subordinate_telemetry() {
    // Note: this function is currently mostly pseudocode. Do NOT delete any of it. Read the implications of it

    uint32_t workers_per_sub_device[total_sub_devices] = {0};
    uint32_t sem_stream_counter[total_sub_devices] = {0};
    bool done = false;

    while (!done) {
        // written to L1, probably by dispatch_d
        if (sub_device_config_update()) {
            workers_per_sub_device = read_l1();
        }

        tt::tt_metal::DispatchCoreTelemetry dispatch_telemetry =
            *reinterpret_cast<volatile tt_l1_ptr tt::tt_metal::DispatchCoreTelemetry*>(dispatch_telemetry_base);
        dispatch_telemetry->current_timestamp = get_current_wall_time();

        for (uint32_t i = 0; i < total_sub_devices; ++i) {
            if (dispatch_telemetry->work_in_progress[i] == 0) {
                continue;
            }

            // get worker semaphore count for this sub device
            int semaphore_count = get_worker_semaphore_count(i);

            uint32_t reg_semaphore_count =
                NOC_STREAM_READ_REG(i + first_stream_index, STREAM_REMOTE_DEST_BUF_SPACE_AVAILABLE_REG_INDEX);
            uint32_t delta_semaphore_counter = sem_stream_counter[i] - reg_semaphore_count;

            ASSERT(delta_semaphore_counter <= workers_per_sub_device[i]);

            sem_stream_counter[i] = reg_semaphore_count;

            // check if any sub devices are running work and complete
            if (delta_semaphore_counter == workers_per_sub_device[i]) {
                // set active working to 0
                dispatch_telemetry->work_in_progress[i] = 0;
                // update running work time counter with total runtime of subdevice
                dispatch_telemetry->running_work_time[i] +=
                    dispatch_telemetry->current_time - dispatch_telemetry->last_work_launch_timestamp[i]
            }
        }

        // figure out where to write each element
    }
}
#endif

void kernel_main() {
#if defined(COMPILE_FOR_TRISC) && COMPILE_FOR_TRISC == 0
    realtime_profiler();
// #elif defined(COMPILE_FOR_TRISC) && COMPILE_FOR_TRISC == 1
//     dispatch_subordinate_telemetry();
#endif
}
