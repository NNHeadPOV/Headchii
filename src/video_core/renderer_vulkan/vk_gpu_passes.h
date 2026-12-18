// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <memory>
#include <source_location>
#include <string>
#include <utility>
#include <vector>

#include "common/common_types.h"
#include "video_core/vulkan_common/vulkan_cmd_stats.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

class Device;
class MasterSemaphore;

/// HEADCHI_GPU_PASSES=1 (boot, default 0): where GPU render-pass time goes,
/// pass by pass. On the Vulkan worker, the command buffer wrappers report every command in
/// recording order (vk::PassHook). A GPU timestamp (bottom of pipe) is written at every boundary:
/// the start and end of each render pass, and each change between groups of commands outside
/// passes (dispatches, copies and clears, barriers, labelled work such as DLSS). One segment is the
/// time from the previous stamp to its own, so the segments of a submission add up to its time on
/// the card. The upload command buffer (run first) is one segment of its own. Results are read
/// back on the worker when the card has finished a submission, never waited for, and one
/// "GPU passes" block a second goes to the log: per frame, the card's span, its idle time between
/// submissions, and the heaviest segment kinds with their targets (size, formats, load/store),
/// draws, dispatches, barriers, copies and milliseconds.
///
/// The stamps cost card time themselves (each one waits for the work before it): the numbers
/// show what each pass needs alone, the total runs higher than with the timer off. Off: nothing
/// is created and every hook is one thread_local load and a branch.
class GpuPasses final : public vk::PassHook {
public:
    GpuPasses() = default;
    ~GpuPasses();
    GpuPasses(const GpuPasses&) = delete;
    GpuPasses& operator=(const GpuPasses&) = delete;

    /// HEADCHI_GPU_PASSES, read once.
    [[nodiscard]] static bool Enabled();

    /// HEADCHI_GPU_PASSES: "file:line" for a recording site, made once per site and kept for the
    /// session (any thread). Only called while the timer is on.
    [[nodiscard]] static const char* SiteLabel(const std::source_location& where);
    /// The same as a small number (1 and up; 0 when the table is full) for a mem-stage entry,
    /// and back (null for 0).
    [[nodiscard]] static u32 SiteId(const std::source_location& where);
    [[nodiscard]] static const char* SiteOfId(u32 id) noexcept;

    /// The worker (and the scheduler's constructor), with each new pair of command buffers:
    /// reads finished submissions back, logs once a second, starts the next submission's stamps.
    void Begin(const Device& device, vk::CommandBuffer cmdbuf, vk::CommandBuffer upload_cmdbuf,
               MasterSemaphore& master);
    /// The worker, in the submission, before either command buffer ends: closes the last
    /// segment and stamps the end of the uploads.
    void End(vk::CommandBuffer cmdbuf, vk::CommandBuffer upload_cmdbuf, u64 tick);

    /// What the worker installs as vk::t_pass_hook (null while off).
    [[nodiscard]] vk::PassHook* Hook() noexcept {
        return active ? this : nullptr;
    }

    void OnCommand(VkCommandBuffer cmdbuf, vk::PassEvent event, u64 amount,
                   u64 extra) noexcept override;
    void OnTarget(const vk::PassTarget& target) noexcept override;
    void OnProgram(VkPipelineBindPoint point, u64 hash_a, u64 hash_b,
                   const char* label) noexcept override;
    void OnLabel(VkCommandBuffer cmdbuf, const char* label, bool begin) noexcept override;
    void OnSite(const char* site) noexcept override;

private:
    enum class Kind : u8 {
        None,     ///< no command yet in this segment
        Start,    ///< the submission's first stamp (top of the upload command buffer)
        Uploads,  ///< the upload command buffer
        Pass,     ///< one render pass, begin to end (stores and resolves included)
        Compute,  ///< dispatches outside passes
        Transfer, ///< copies, blits, resolves, clears and fills outside passes
        Barrier,  ///< (unused: a barrier counts on the open group, else on the next)
        Label,    ///< labelled work (DLSS: commands the wrappers do not see)
        Other,    ///< anything left at the end of the submission
    };

    struct Segment {
        Kind kind{Kind::None};
        bool present{};                ///< inside BlitScreen's presentation bracket
        const char* label{};           ///< a Label's name, or an internal compute pass's
        vk::PassTarget target{};       ///< a Pass's targets
        u64 program{};                 ///< the first compute program (Compute)
        const char* site{};            ///< Compute and Transfer: the Record site ("file:line")
        u32 draws{};
        u32 dispatches{};
        u64 groups{};                  ///< dispatched workgroups
        u32 barriers{};
        u32 barrier_items{};
        u32 wide_barriers{};           ///< with ALL_COMMANDS, ALL_GRAPHICS or BOTTOM/TOP on a side
        u32 src_stages{};              ///< every barrier's source stages, ORed
        u32 dst_stages{};
        u32 clears{};
        u32 copies{};                  ///< buffer copies, uploads, downloads, image copies, blits
        u64 bytes{};                   ///< buffer copy and fill bytes
        u64 texels{};                  ///< texels written by uploads, image copies and blits
    };

    struct Submission {
        u64 tick{};
        u64 first{}; ///< its first stamp (sequence number)
        u32 count{}; ///< stamps it holds
    };

    /// One line of the 1 s block: segments with the same kind and targets (or program).
    struct Row {
        u64 key{};
        Segment sample{};
        double ms{};
        double max_ms{};
        u32 count{};
        u64 draws{};
        u64 dispatches{};
        u64 groups{};
        u64 barriers{};
        u64 wide_barriers{};
        u32 src_stages{};
        u32 dst_stages{};
        u64 clears{};
        u64 copies{};
        u64 bytes{};
        u64 texels{};
    };

    bool CreatePool(const Device& device);
    void Poll(MasterSemaphore& master);
    void ReadSubmission(const Submission& submission);
    void Account(const Segment& segment, double ms);
    void Report(u64 now_ns);
    static u64 RowKey(const Segment& segment);
    static std::string Describe(const Row& row);

    /// Writes the next stamp into `cmdbuf`, ending `segment`; false when out of stamps.
    bool WriteStampAt(VkCommandBuffer cmdbuf, VkPipelineStageFlagBits stage,
                      const Segment& segment);
    /// Stamps the end of the open main segment (if it holds anything).
    void CloseOpen();
    /// Closes the open segment and opens one of `kind`; waiting barriers go into it.
    void Open(Kind kind);
    static Kind KindOutside(vk::PassEvent event);
    static void Count(Segment& segment, vk::PassEvent event, u64 amount, u64 extra) noexcept;
    static void Absorb(Segment& into, const Segment& from) noexcept;

    static constexpr u32 Slots = 1u << 16;        ///< timestamp ring
    static constexpr u32 MaxPerSubmission = 8192; ///< stamps one submission may take
    static constexpr u32 MaxPending = 512;        ///< submissions not read back yet

    const Device* device{};
    const vk::DeviceDispatch* dld{};
    MasterSemaphore* master_semaphore{};
    vk::QueryPool pool;
    double period_ns{};
    u64 mask{};
    bool failed{};
    bool active{};       ///< this submission is being stamped
    bool overflowed{};   ///< this submission ran out of stamps
    u64 last_tick{};     ///< the newest submission with stamps

    VkCommandBuffer main_cmdbuf{};
    VkCommandBuffer upload_handle{};

    std::unique_ptr<Segment[]> segments; ///< by stamp sequence % Slots (made with the pool)
    u64 stamp_next{};    ///< stamps handed out
    u64 stamp_read{};    ///< the oldest not read back and reset yet
    u64 uploads_slot{};  ///< this submission's uploads' end stamp
    Submission current{};
    std::vector<Submission> pending; ///< ring of MaxPending
    size_t pending_head{};
    size_t pending_count{};
    struct ReadResult {
        u64 value;
        u64 available;
    };
    std::vector<ReadResult> read_buffer; ///< ReadSubmission's results, kept between reads

    Segment open{};             ///< the main command buffer's open segment
    Segment uploads{};          ///< the upload command buffer (one segment)
    Segment barriers_waiting{}; ///< barriers while no group is open, for the next
    bool in_pass{};
    bool in_present{};
    const char* label_open{};
    vk::PassTarget next_target{};
    u64 next_program{};
    const char* next_program_label{};
    const char* next_site{}; ///< NoteRecordSite: the site of the commands being recorded

    // Read-back and the 1 s window (worker only).
    u64 previous_end{};   ///< the previous read submission's last stamp
    bool have_previous{};
    u64 window_start_ns{};
    u32 window_frames_recorded{}; ///< presentation brackets recorded in stamped submissions
    u64 window_guest_presents{};  ///< Core::g_nx2_present_count at the window's start
    bool window_guest_presents_valid{}; ///< false until the first report (no start value yet)
    u32 window_submissions{};
    u32 window_dropped{};   ///< submissions not stamped (ring or pending full)
    u32 window_overflow{};  ///< submissions that ran out of stamps
    u32 window_unread{};    ///< submissions whose stamps could not be read
    u32 window_rows_full{}; ///< segments past MaxRows rows (not in the rows)
    u32 window_late_uploads{}; ///< HEADCHI_SUBMIT_LEAN: upload_cmdbuf created after Start stamp
    double window_span_ms{};    ///< each submission's first stamp to its last, summed
    double window_gap_ms{};     ///< idle between one submission's end and the next one's start
    double window_overlap_ms{}; ///< a submission starting before the previous one's last stamp
    double window_present_ms{};
    u64 window_draws{};
    u64 window_barriers{};
    u64 window_wide_barriers{};
    std::array<double, 9> window_kind_ms{};
    std::array<u32, 9> window_kind_count{};
    std::vector<Row> rows;
};

} // namespace Vulkan
