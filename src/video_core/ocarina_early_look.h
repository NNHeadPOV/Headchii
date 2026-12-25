// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include <fmt/format.h>

#include "common/common_types.h"
#include "video_core/ocarina_upscale.h"
#include "video_core/oot_network.h"
#include "video_core/surface.h"
#include "video_core/texture_cache/formatter.h"
#include "video_core/texture_cache/types.h"

namespace VideoCommon {

/// HEADCHI_EARLY_LOOK (boot, 0 = off): only looks at the way Ocarina's picture takes from the fog
/// to the screen, and logs it. Changes no picture, binding, history or jitter. What a pass reads is
/// known only with EDEN_NX2_FRAME_DUMP_SAMPLED=1 beside it (the pipelines keep it only then).
inline bool OcarinaEarlyLookOn() {
    static const bool on = OcarinaSwitch::Read("HEADCHI_EARLY_LOOK", 0) != 0;
    return on;
}

/// An image as one pass has it bound.
struct OcarinaLookPicture {
    bool known{};
    u32 image{};   ///< its slot in the texture cache
    u64 address{}; ///< its guest memory
    u64 written{}; ///< its modification tick: one counter for all images, raised by every write (and
                   ///< by a mere bind as a target); a copy between images of one memory hands it on
    u32 view{};
    u32 generation{};
    VideoCore::Surface::PixelFormat format{};       ///< the view's
    VideoCore::Surface::PixelFormat image_format{}; ///< the image's own
    u32 width{};
    u32 height{};
    SubresourceRange range{};

    [[nodiscard]] constexpr bool SameImage(const OcarinaLookPicture& other) const {
        return known && other.known && image == other.image && address == other.address;
    }
    [[nodiscard]] constexpr bool SameMemory(const OcarinaLookPicture& other) const {
        return known && other.known && address != 0 && address == other.address;
    }
    [[nodiscard]] constexpr bool SameView(const OcarinaLookPicture& other) const {
        return SameImage(other) && view == other.view && generation == other.generation &&
               range == other.range;
    }
    /// The same image with nothing written to it in between. A slot used again for another image
    /// has another tick.
    [[nodiscard]] constexpr bool SameContent(const OcarinaLookPicture& other) const {
        return SameImage(other) && written == other.written;
    }
};

enum class OcarinaLookRole : u8 { None, Fog, Tone, Final };

/// What became of a late DLSS that was asked for: known only once the card is through with it.
enum class OcarinaLookOutcome : u8 { Pending, Done, Failed };

/// What a draw's programs say it is.
[[nodiscard]] constexpr OcarinaLookRole OcarinaLookRoleOf(std::span<const u64> hashes,
                                                          u64 fragment) {
    if (fragment == 0x3ddfb1d7a854c849ULL) {
        return OcarinaLookRole::Fog;
    }
    if (OotNetwork::IsTonemapShader(fragment)) {
        return OcarinaLookRole::Tone;
    }
    if (fragment == 0x52402d8e8ab55263ULL &&
        std::ranges::find(hashes, 0x16aff33d999f993fULL) != hashes.end()) {
        return OcarinaLookRole::Final;
    }
    return OcarinaLookRole::None;
}

struct OcarinaLookPass {
    enum class Kind : u8 { Draw, Dispatch, Clear, Blit };
    struct Read {
        OcarinaLookPicture picture;
        u32 stage{}; ///< 0 vertex .. 4 fragment, 5 compute
        u32 place{}; ///< which of the stage's textures, in the program's order
    };
    struct Target {
        OcarinaLookPicture picture;
        bool writes{}; ///< a colour of it is written; else only bound
        bool blends{}; ///< what is there shows through
        u32 source{};  ///< the game's blend factors for colour
        u32 dest{};
    };

    Kind kind{};
    OcarinaLookRole role{};
    u64 vertex{};
    u64 program{}; ///< fragment or compute
    std::span<const Read> reads{};
    std::span<const Target> targets{};
    OcarinaLookPicture depth{}; ///< bound as the depth target
    bool tests_depth{};
    bool writes_depth{};
    u32 elements{};
    std::array<s32, 4> viewport{}; ///< x, y, width, height
    bool scissor{};
    bool covers{true}; ///< viewport and scissor let it reach the whole target, or nobody checked
};

/// One thread (Back) only, no lock.
class OcarinaEarlyLook {
public:
    using Picture = OcarinaLookPicture;
    using Pass = OcarinaLookPass;
    using Role = OcarinaLookRole;
    using Outcome = OcarinaLookOutcome;

    /// What was seen of the way from the fog to the screen. Up to FirstOpen: a break of it. From
    /// there: no break seen, but a link is not proven, so the frame is not whole either. From
    /// FirstNote on: things the early place has to know that say nothing against the way.
    enum class Why : u32 {
        NoFog,
        ManyFogs,
        FogElsewhere,
        CameraMoved,
        Changed,
        NoTone,
        ManyTones,
        ToneOther,
        NoLate,
        ManyLates,
        NotDlss,
        LateFailed,
        LateOther,
        NoFinal,
        ManyFinals,
        FinalOther,
        FirstOpen,
        NotShown = FirstOpen,
        Covered,
        LatePending,
        ContentOther,
        PlaceUnsure,
        DepthUnseen,
        LateDepthStale,
        LateDepthOther,
        Lost,
        Full,
        FirstNote,
        SecondCamera = FirstNote,
        CameraView,
        CameraElsewhere,
        CameraUnread,
        FogBeside,
        FogWritesDepth,
        FogNoDepth,
        OpaqueAfterFog,
        DepthWritten,
        LateDepthView,
        AliasTone,
        AliasLate,
        AliasFinal,
        DrawnOver,
        Count,
    };

    static constexpr const char* WhyText(Why why) {
        constexpr std::array texts{
            "no fog",
            "several fogs on the camera's image",
            "fog only on another image",
            "camera taken again after the fog",
            "the picture was cleared, copied over or written by a dispatch on the way",
            "no known tone mapping",
            "several tone mappings",
            "tone mapping does not read the fog's image",
            "no late upscale recorded",
            "several late upscales",
            "the late upscale was not DLSS",
            "DLSS failed on the worker",
            "the late upscale does not read the tone mapping's image",
            "no known final draw",
            "several final draws",
            "the final draw does not read DLSS's image",
            "final image not seen handed over as it was drawn",
            "an opaque draw that can cover the whole picture on the way",
            "the late upscale was not finished when the frame was judged",
            "another level or layer was taken, or an image of the same memory without the same write",
            "read at several places, or at another than before",
            "depth changed between passes after the fog",
            "the late upscale has the fog's depth in a view made anew or of another range",
            "the late upscale has another depth image",
            "a followed view went away",
            "more passes or images than the list holds",
            "second camera on the same image",
            "today's camera again in another view of its image",
            "camera of that size on another image",
            "a scene draw whose camera was not looked at",
            "another fog on another image",
            "the fog writes depth",
            "the fog has no depth of the scene's size",
            "opaque draw into the scene after the fog",
            "depth written after the fog",
            "the late upscale has the fog's depth image in another view",
            "tone mapping reads another image of the same memory",
            "the late upscale reads another image of the same memory",
            "the final draw reads another image of the same memory",
            "drawn over after the tone mapping or DLSS",
        };
        static_assert(texts.size() == static_cast<size_t>(Why::Count));
        return texts[static_cast<size_t>(why)];
    }

    static constexpr u64 SummaryFrames = 600;
    static constexpr u64 WarmFrames = 300;  ///< camera frames before the first list
    static constexpr u32 FirstLists = 3;    ///< whole frames listed then
    static constexpr u64 GapFrames = 30;    ///< without a camera: a load, a menu
    static constexpr u64 SettleFrames = 60; ///< camera frames after it before a frame is listed
    static constexpr u32 AfterGapLists = 4;
    static constexpr u32 NewReasonLists = 5;
    /// A frame is judged this many frames later: then its picture was handed over and the card is
    /// through with it, or it says so.
    static constexpr u64 JudgeAfter = 8;

    /// Whether a pass's reads matter: they cost a look-up each.
    [[nodiscard]] constexpr bool WantsReads(Role role) const {
        return role != Role::None || followed_count != 0;
    }

    /// Before a pass touches the texture cache. `written_now(picture)`: its image's modification
    /// tick, or nullopt when its view is gone. A tick that moved since the last pass: somebody
    /// wrote it unseen (a copy, an upload).
    template <typename F>
    constexpr void Before(F&& written_now) {
        for (size_t i = 0; i < followed_count; ++i) {
            Followed& f = followed[i];
            if (f.lost) {
                continue;
            }
            const std::optional<u64> now = written_now(f.picture);
            if (now && *now == f.picture.written) {
                continue;
            }
            Noted* const noted = Note(Noted::What::Unseen, 0, 0);
            if (noted) {
                noted->target_count = 1;
                noted->targets[0].picture = f.picture;
            }
            if (!now) {
                f.lost = true;
                Set(Why::Lost);
                continue;
            }
            f.picture.written = *now;
            Replaced(i);
        }
    }

    /// A draw with the scene's kind of target and a scene camera. `taken`: this is the sample
    /// today's tracker took for the frame, else one read for the look alone.
    constexpr void Camera(const Picture& picture, std::span<const f32, 16> current,
                          std::span<const f32, 16> previous, bool taken) {
        if (taken) {
            if (fog_count != 0) {
                Set(Why::CameraMoved);
            }
            scene = picture;
        }
        for (size_t i = 0; i < camera_count; ++i) {
            CameraSeen& seen = cameras[i];
            if (seen.picture.SameView(picture) && std::ranges::equal(seen.current, current) &&
                std::ranges::equal(seen.previous, previous)) {
                ++seen.draws;
                seen.taken |= taken;
                if (taken) {
                    todays = i;
                }
                return;
            }
        }
        if (camera_count == cameras.size()) {
            Set(Why::Full);
            return;
        }
        if (taken) {
            todays = camera_count;
        }
        CameraSeen& seen = cameras[camera_count++];
        seen = {.picture = picture, .first = passes, .draws = 1, .taken = taken};
        std::ranges::copy(current, seen.current.begin());
        std::ranges::copy(previous, seen.previous.begin());
    }

    /// A scene draw whose camera could not be read without changing the buffer cache's own state.
    constexpr void CameraUnread() {
        Set(Why::CameraUnread);
    }

    constexpr void Tell(const Pass& pass) {
        ++passes;
        if (pass.role == Role::Fog) {
            TellFog(pass);
            return;
        }
        if (followed_count == 0) {
            before_fog += pass.kind == Pass::Kind::Draw && !pass.targets.empty() &&
                          pass.targets[0].picture.SameImage(scene);
            if (pass.role != Role::None) {
                NotePass(pass); // a tone mapping or final draw without a fog
                tones += pass.role == Role::Tone;
            }
            FinalNow(pass);
            return;
        }
        const bool reads = std::ranges::any_of(
            pass.reads, [this](const auto& read) { return Find(read.picture) != None; });
        const bool reads_picture = std::ranges::any_of(pass.reads, [this](const auto& read) {
            return Find(read.picture) != None && !IsFogDepth(read.picture);
        });
        const bool menu_draw = At(Stage::Final) && pass.role == Role::None && !reads &&
                               pass.kind == Pass::Kind::Draw && !pass.targets.empty() &&
                               pass.targets[0].picture.SameImage(followed[here].picture);
        const bool can_cover =
            pass.covers && std::ranges::any_of(pass.targets, [](const auto& target) {
                return target.writes && !target.blends;
            });
        const bool writes =
            std::ranges::any_of(pass.targets,
                                [this](const auto& target) {
                                    return target.writes && Find(target.picture) != None;
                                }) ||
            (pass.writes_depth && Find(pass.depth) != None);
        interface_draws += menu_draw;
        if (menu_draw ? can_cover : pass.role != Role::None || reads || writes) {
            NotePass(pass);
        }
        // Where the picture is now, before this pass's own output counts.
        for (const auto& target : pass.targets) {
            if (target.writes && Find(target.picture) != None) {
                Wrote(pass, target);
            }
        }
        if (pass.writes_depth && IsFogDepth(pass.depth) && stage < Stage::Late) {
            Set(Why::DepthWritten);
            ++depth_draws;
        }
        if (pass.role == Role::Tone) {
            ++tones;
            Step(pass, Stage::Tone, Why::ToneOther, Why::AliasTone);
        } else if (pass.role == Role::Final) {
            Step(pass, Stage::Final, Why::FinalOther, Why::AliasFinal);
        }
        FinalNow(pass);
        if (reads_picture) {
            for (const auto& target : pass.targets) {
                if (target.writes && target.picture.width >= scene.width &&
                    target.picture.height >= scene.height) {
                    Follow(target.picture, pass.program);
                }
            }
        }
        Keep(pass);
    }

    /// Today's upscaler was asked to take the game's upscale pass (told right after that dispatch).
    /// `recorded`: it went into the queue, no more. What became of it is asked by `tick` later.
    constexpr void Late(const Picture& colour, const Picture& depth, const Picture& target,
                        bool recorded, bool dlss, u64 tick) {
        if (Noted* const noted = Note(Noted::What::Late, dlss, recorded ? 1 : 0)) {
            noted->read_count = 2;
            noted->reads[0].picture = colour;
            noted->reads[1].picture = depth;
            noted->target_count = 1;
            noted->targets[0].picture = target;
        }
        if (!recorded) {
            return;
        }
        ++lates;
        late_tick = tick;
        if (!dlss) {
            Set(Why::NotDlss);
        }
        NoteInput(colour);
        if (followed_count == 0) {
            return;
        }
        if (!At(Stage::Tone) || !colour.SameMemory(followed[here].picture)) {
            Set(Why::LateOther);
        } else {
            if (!colour.SameImage(followed[here].picture)) {
                Set(Why::AliasLate);
            }
            if (colour.written != followed[here].picture.written ||
                colour.range != followed[here].picture.range) {
                Set(Why::ContentOther);
            }
        }
        LateDepth(depth);
        Go(Stage::Late, target, 0);
    }

    /// An image given to the screen's composition. Comes before this frame's EndFrame.
    constexpr void Shown(const Picture& picture) {
        ++window.presents;
        ++handed;
        const auto credit = [&](bool& seen, u64 age) {
            if (seen) {
                ++window.again;
                return;
            }
            seen = true;
            ++window.age[(std::min<size_t>)(age, window.age.size() - 1)];
        };
        if (final_picture.SameContent(picture)) {
            if (final_picture.range != picture.range) {
                Set(Why::ContentOther);
                ++window.other_presents;
                shown_other = picture;
                return;
            }
            credit(shown, 0);
            return;
        }
        bool rewritten = final_picture.SameImage(picture);
        for (u64 age = 1; age <= recent.size(); ++age) {
            Verdict* const verdict = Recent(age);
            if (verdict && verdict->final_picture.SameContent(picture)) {
                if (verdict->final_picture.range != picture.range) {
                    verdict->why |= u64{1} << static_cast<u32>(Why::ContentOther);
                    ++window.other_presents;
                    shown_other = picture;
                    return;
                }
                credit(verdict->shown, age);
                return;
            }
            rewritten |= verdict && verdict->final_picture.SameImage(picture);
        }
        ++(rewritten ? window.rewritten : window.other_presents);
        shown_other = picture;
    }

    /// Frames whose verdict had this reason since the last summary.
    [[nodiscard]] constexpr u64 Frames(Why reason) const {
        return window.why[static_cast<size_t>(reason)];
    }
    [[nodiscard]] constexpr u64 Judged() const {
        return window.judged;
    }
    /// No break seen, links may be open.
    [[nodiscard]] constexpr u64 Unbroken() const {
        return window.unbroken;
    }
    /// Every link seen, the worker's DLSS and the handover too.
    [[nodiscard]] constexpr u64 Whole() const {
        return window.whole;
    }
    [[nodiscard]] constexpr u64 Rewritten() const {
        return window.rewritten;
    }
    [[nodiscard]] constexpr u64 Again() const {
        return window.again;
    }
    [[nodiscard]] constexpr u64 OtherImages() const {
        return window.other_presents;
    }

    /// The lines to log for this frame; mostly none. `outcome(tick)`: what became of the DLSS
    /// recorded at that tick.
    template <typename F>
    [[nodiscard]] constexpr std::vector<std::string> EndFrame(u64 frame, u64 present, F&& outcome) {
        std::vector<std::string> lines;
        const s64 ahead = static_cast<s64>(present) - static_cast<s64>(frame);
        if (window.frames++ == 0) {
            window.first_frame = frame;
            window.first_present = present;
            window.least_ahead = window.most_ahead = ahead;
        }
        window.last_frame = frame;
        window.last_present = present;
        window.least_ahead = (std::min)(window.least_ahead, ahead);
        window.most_ahead = (std::max)(window.most_ahead, ahead);
        window.silent += handed == 0;
        // The frame whose picture had the longest time to be shown.
        Verdict& slot = recent[ended % recent.size()];
        if (ended >= recent.size()) {
            Settle(slot, outcome);
        }
        slot = {.frame = frame, .present = present};
        if (scene.known) {
            Judge();
            slot.valid = true;
            slot.shown = shown;
            slot.recorded = lates != 0;
            slot.late_tick = late_tick;
            slot.why = why;
            slot.final_picture = final_picture;
            window.one_fog += fog_count == 1;
            window.lights += lights;
            window.most_lights = (std::max)(window.most_lights, lights);
            window.opaque += opaque_draws;
            window.depth_draws += depth_draws;
            if (camera_gap >= GapFrames && camera_frames != 0) {
                after_gap = 0;
            }
            camera_gap = 0;
            ++camera_frames;
            if (after_gap && ++*after_gap >= SettleFrames && camera_frames > WarmFrames) {
                after_gap.reset();
                if (gap_lists < AfterGapLists) {
                    ++gap_lists;
                    List(lines, frame, present, "settled after a stretch without a camera");
                }
            } else if (camera_frames > WarmFrames && first_lists < FirstLists) {
                ++first_lists;
                List(lines, frame, present, "one of the first after warm-up");
            } else if (const u64 fresh = why & (Breaks | Open) & ~listed;
                       camera_frames > WarmFrames && fresh != 0 && reason_lists < NewReasonLists) {
                ++reason_lists;
                List(lines, frame, present, "a reason not seen before");
            }
            if (camera_frames > WarmFrames) {
                listed |= why;
            }
        } else {
            ++window.no_camera;
            ++camera_gap;
        }
        ++ended;
        if (window.frames == SummaryFrames) {
            Summarize(lines);
        }
        ResetFrame();
        return lines;
    }

    /// The last lines, when the game stops: the frames since the last summary, and the end mark.
    [[nodiscard]] constexpr std::vector<std::string> Finish() {
        std::vector<std::string> lines;
        const u64 last = window.frames != 0 ? window.last_frame : end_frame;
        if (window.settled != 0) {
            Summarize(lines);
        }
        End(lines, last);
        return lines;
    }

private:
    enum class Stage : u32 { Nothing, Fog, Tone, Late, Final };
    static constexpr size_t None = ~size_t{0};
    static constexpr u64 Breaks = (u64{1} << static_cast<u32>(Why::FirstOpen)) - 1;
    static constexpr u64 Open = ((u64{1} << static_cast<u32>(Why::FirstNote)) - 1) & ~Breaks;
    static_assert(static_cast<u32>(Why::Count) <= 64);

    struct Followed {
        Picture picture;
        u64 writer{}; ///< the program that made it, 0: the upscaler
        bool lost{};
    };
    struct CameraSeen {
        Picture picture;
        std::array<f32, 16> current{};
        std::array<f32, 16> previous{};
        u32 first{};
        u32 draws{};
        bool taken{};
    };
    struct Noted {
        enum class What : u8 { Draw, Dispatch, Clear, Blit, Late, Unseen };
        What what{};
        Role role{};
        u64 vertex{};
        u64 program{};
        u32 at{};
        u32 last{};
        u32 times{};
        u32 elements{};
        std::array<s32, 4> viewport{};
        bool scissor{};
        bool tests_depth{};
        bool writes_depth{};
        Picture depth;
        u32 read_count{};
        u32 more_reads{}; ///< bound beside the ones kept
        u32 target_count{};
        std::array<Pass::Read, 12> reads{};
        std::array<Pass::Target, 4> targets{};
    };
    struct Verdict {
        u64 frame{};
        u64 present{};
        bool valid{}; ///< it had a scene camera
        bool shown{};
        bool recorded{};
        u64 late_tick{};
        u64 why{};
        Picture final_picture;
    };
    struct Input {
        u64 writer{};
        u32 kind{}; ///< 0: nothing followed, 1: the same image, 2: another image of its memory
        VideoCore::Surface::PixelFormat image_format{};
        u64 frames{};
    };
    /// Where a known program had the picture bound the first time.
    struct Place {
        u64 program{};
        u32 stage{};
        u32 place{};
        u64 times{}; ///< since the last summary
    };
    struct Window {
        u64 frames{}, first_frame{}, last_frame{}, first_present{}, last_present{};
        s64 least_ahead{}, most_ahead{}; ///< of the present number before the frame number
        u64 no_camera{}, one_fog{};
        u64 settled{}, judged_first{}, judged_last{}, judged_first_present{}, judged_last_present{};
        u64 judged{}, unbroken{}, whole{};
        u64 presents{}, again{}, rewritten{}, other_presents{}, silent{};
        u64 lights{}, opaque{}, depth_draws{};
        u32 most_lights{};
        std::array<u64, 5> age{};
        std::array<u64, static_cast<size_t>(Why::Count)> why{};
        std::array<Input, 6> inputs{};
    };

    constexpr void Set(Why reason) {
        why |= u64{1} << static_cast<u32>(reason);
    }

    [[nodiscard]] constexpr bool At(Stage wanted) const {
        return stage == wanted && here < followed_count;
    }

    [[nodiscard]] constexpr size_t Find(const Picture& picture) const {
        for (size_t i = 0; i < followed_count; ++i) {
            if (followed[i].picture.SameImage(picture)) {
                return i;
            }
        }
        return None;
    }

    constexpr size_t Follow(const Picture& picture, u64 writer) {
        if (!picture.known) {
            return None;
        }
        size_t index = Find(picture);
        if (index == None) {
            if (followed_count == followed.size()) {
                Set(Why::Full);
                return None;
            }
            index = followed_count++;
        }
        followed[index] = {.picture = picture, .writer = writer};
        return index;
    }

    [[nodiscard]] constexpr bool IsFogDepth(const Picture& picture) const {
        return std::ranges::any_of(std::span{fog_depths}.first(fog_depth_count),
                                   [&](const Picture& p) { return p.SameImage(picture); });
    }

    constexpr Noted* Note(Noted::What what, u64 vertex, u64 program) {
        if (noted_count == noted.size()) {
            Set(Why::Full);
            return nullptr;
        }
        Noted& n = noted[noted_count++];
        n = {};
        n.what = what;
        n.vertex = vertex;
        n.program = program;
        n.at = n.last = passes;
        n.times = 1;
        return &n;
    }

    constexpr void NotePass(const Pass& pass) {
        if (noted_count != 0 && pass.role == Role::None && pass.kind == Pass::Kind::Draw) {
            // The same kind of draw again (a glow after a glow): counted, not listed.
            Noted& last = noted[noted_count - 1];
            if (last.what == Noted::What::Draw && last.role == Role::None &&
                last.vertex == pass.vertex && last.program == pass.program &&
                last.writes_depth == pass.writes_depth && last.target_count != 0 &&
                !pass.targets.empty() &&
                last.targets[0].picture.SameImage(pass.targets[0].picture) &&
                last.targets[0].blends == pass.targets[0].blends) {
                last.last = passes;
                ++last.times;
                return;
            }
        }
        Noted* const n = Note(static_cast<Noted::What>(pass.kind), pass.vertex, pass.program);
        if (!n) {
            return;
        }
        n->role = pass.role;
        n->elements = pass.elements;
        n->viewport = pass.viewport;
        n->scissor = pass.scissor;
        n->tests_depth = pass.tests_depth;
        n->writes_depth = pass.writes_depth;
        n->depth = pass.depth;
        for (const auto& read : pass.reads) {
            // Of the known passes everything they bind, of others what is followed.
            if ((pass.role == Role::None && Find(read.picture) == None) ||
                n->read_count == n->reads.size()) {
                ++n->more_reads;
                continue;
            }
            n->reads[n->read_count++] = read;
        }
        for (const auto& target : pass.targets) {
            if (n->target_count == n->targets.size()) {
                break;
            }
            n->targets[n->target_count++] = target;
        }
    }

    constexpr void TellFog(const Pass& pass) {
        NotePass(pass);
        if (pass.targets.empty() || !pass.targets[0].picture.SameImage(scene) ||
            pass.targets[0].picture.range != scene.range) {
            ++fogs_elsewhere;
            Keep(pass);
            return;
        }
        if (++fog_count != 1) {
            Keep(pass);
            return;
        }
        Go(Stage::Fog, pass.targets[0].picture, pass.program);
        const auto depth = [&](const Picture& picture) {
            if (picture.known && picture.width == scene.width && picture.height == scene.height &&
                picture.image_format == VideoCore::Surface::PixelFormat::D32_FLOAT &&
                fog_depth_count < fog_depths.size()) {
                fog_depths[fog_depth_count++] = picture;
                Follow(picture, 0);
            }
        };
        depth(pass.depth);
        for (const auto& read : pass.reads) {
            depth(read.picture);
        }
        if (fog_depth_count == 0) {
            Set(Why::FogNoDepth);
        }
        if (pass.writes_depth) {
            Set(Why::FogWritesDepth);
        }
    }

    /// The picture goes on in `picture`.
    constexpr void Go(Stage next, const Picture& picture, u64 writer) {
        stage = next;
        here = Follow(picture, writer);
    }

    constexpr void Step(const Pass& pass, Stage next, Why other, Why alias) {
        const bool in_turn = At(static_cast<Stage>(static_cast<u32>(next) - 1));
        const Pass::Read* found = nullptr;
        u32 places = 0;
        for (const auto& read : pass.reads) {
            if (in_turn && read.picture.SameMemory(followed[here].picture)) {
                found = found ? found : &read;
                ++places;
            }
        }
        if (!found) {
            Set(other);
        } else {
            if (!found->picture.SameImage(followed[here].picture)) {
                Set(alias);
            }
            if (found->picture.written != followed[here].picture.written ||
                found->picture.range != followed[here].picture.range) {
                Set(Why::ContentOther);
            }
            if (!SamePlace(pass.program, *found) || places != 1) {
                Set(Why::PlaceUnsure);
            }
        }
        Go(next, pass.targets.empty() ? Picture{} : pass.targets[0].picture, pass.program);
    }

    /// Whether this program has the picture bound where it had it the first time. What it does with
    /// it there, nobody asks.
    constexpr bool SamePlace(u64 program, const Pass::Read& read) {
        for (Place& known : seen_places) {
            if (known.program == 0) {
                known = {program, read.stage, read.place, 0};
            }
            if (known.program == program) {
                const bool same = known.stage == read.stage && known.place == read.place;
                known.times += same;
                return same;
            }
        }
        Set(Why::Full);
        return false;
    }

    /// The final image as this pass leaves it.
    constexpr void FinalNow(const Pass& pass) {
        if (pass.role == Role::Final) {
            ++finals;
            final_picture = pass.targets.empty() ? Picture{} : pass.targets[0].picture;
            return;
        }
        for (const auto& target : pass.targets) {
            if (target.picture.SameImage(final_picture)) {
                final_picture.written = target.picture.written;
            }
        }
    }

    constexpr void LateDepth(const Picture& depth) {
        bool image = false;
        bool range = false;
        for (const Picture& fog : std::span{fog_depths}.first(fog_depth_count)) {
            if (!fog.SameImage(depth)) {
                continue;
            }
            if (fog.SameView(depth)) {
                return;
            }
            image = true;
            // Another view of the same part is as good; the same view made anew is not known to be.
            range |= fog.view != depth.view && fog.range == depth.range;
        }
        Set(!image  ? Why::LateDepthOther
            : range ? Why::LateDepthView
                    : Why::LateDepthStale);
    }

    /// A pass that is not the next step writes a followed picture.
    constexpr void Wrote(const Pass& pass, const Pass::Target& target) {
        const size_t index = Find(target.picture);
        if (pass.role != Role::None || index != here || stage == Stage::Nothing) {
            return;
        }
        if (pass.kind != Pass::Kind::Draw) {
            Set(Why::Changed);
            return;
        }
        if (stage == Stage::Fog) {
            ++lights;
            if (!target.blends) {
                ++opaque_draws;
                Set(Why::OpaqueAfterFog);
                // Geometry reaches the whole target too, so here only what looks like a sheet.
                if (pass.covers && (pass.elements <= 6 || !pass.tests_depth)) {
                    Set(Why::Covered);
                }
            }
            return;
        }
        if (stage != Stage::Final) {
            Set(Why::DrawnOver);
        }
        if (!target.blends && pass.covers) {
            Set(Why::Covered);
        }
    }

    /// A followed picture changed between two passes.
    constexpr void Replaced(size_t index) {
        if (index == here) {
            Set(Why::Changed);
        } else if (IsFogDepth(followed[index].picture) && stage < Stage::Late) {
            Set(Why::DepthUnseen);
        }
    }

    /// The ticks as this pass left them.
    constexpr void Keep(const Pass& pass) {
        const auto keep = [this](const Picture& picture) {
            if (const size_t index = Find(picture); index != None) {
                followed[index].picture.written = picture.written;
            }
        };
        for (const auto& read : pass.reads) {
            keep(read.picture);
        }
        for (const auto& target : pass.targets) {
            keep(target.picture);
        }
        keep(pass.depth);
    }

    constexpr void NoteInput(const Picture& colour) {
        Input input{.image_format = colour.image_format};
        for (size_t i = 0; i < followed_count && input.kind != 1; ++i) {
            if (followed[i].picture.SameMemory(colour)) {
                input.kind = followed[i].picture.SameImage(colour) ? 1 : 2;
                input.writer = followed[i].writer;
            }
        }
        for (Input& known : window.inputs) {
            if (known.frames == 0) {
                known = input;
            }
            if (known.writer == input.writer && known.kind == input.kind &&
                known.image_format == input.image_format) {
                ++known.frames;
                return;
            }
        }
    }

    constexpr void Judge() {
        if (fog_count == 0) {
            Set(fogs_elsewhere != 0 ? Why::FogElsewhere : Why::NoFog);
        } else if (fogs_elsewhere != 0) {
            Set(Why::FogBeside);
        }
        if (fog_count > 1) {
            Set(Why::ManyFogs);
        }
        if (tones != 1) {
            Set(tones == 0 ? Why::NoTone : Why::ManyTones);
        }
        if (lates != 1) {
            Set(lates == 0 ? Why::NoLate : Why::ManyLates);
        }
        if (finals != 1) {
            Set(finals == 0 ? Why::NoFinal : Why::ManyFinals);
        }
        for (size_t i = 0; i < camera_count; ++i) {
            const CameraSeen& camera = cameras[i];
            if (camera.taken) {
                continue;
            }
            if (camera.picture.SameImage(scene)) {
                const bool same = todays < camera_count &&
                                  std::ranges::equal(camera.current, cameras[todays].current) &&
                                  std::ranges::equal(camera.previous, cameras[todays].previous);
                Set(same ? Why::CameraView : Why::SecondCamera);
            } else if (u64{camera.picture.width} * camera.picture.height >=
                       u64{scene.width} * scene.height) {
                Set(Why::CameraElsewhere);
            }
        }
    }

    /// The frame `age` frames before the one running, 1 = the last that ended.
    [[nodiscard]] constexpr Verdict* Recent(u64 age) {
        if (age > ended) {
            return nullptr;
        }
        Verdict& verdict = recent[(ended - age) % recent.size()];
        return verdict.valid ? &verdict : nullptr;
    }

    template <typename F>
    constexpr void Settle(const Verdict& verdict, F&& outcome) {
        if (window.settled++ == 0) {
            window.judged_first = verdict.frame;
            window.judged_first_present = verdict.present;
        }
        window.judged_last = verdict.frame;
        window.judged_last_present = verdict.present;
        if (!verdict.valid) {
            return;
        }
        u64 all = verdict.why;
        const auto set = [&all](Why reason) { all |= u64{1} << static_cast<u32>(reason); };
        if (!verdict.shown) {
            set(Why::NotShown);
        }
        if (verdict.recorded) {
            const Outcome became = outcome(verdict.late_tick);
            if (became == Outcome::Failed) {
                set(Why::LateFailed);
            } else if (became == Outcome::Pending) {
                set(Why::LatePending);
            }
        }
        ++window.judged;
        window.unbroken += (all & Breaks) == 0;
        window.whole += (all & (Breaks | Open)) == 0;
        for (u32 i = 0; i < static_cast<u32>(Why::Count); ++i) {
            window.why[i] += (all >> i) & 1;
        }
    }

    [[nodiscard]] static std::string Text(const Picture& p) {
        if (!p.known) {
            return "none";
        }
        std::string text = fmt::format("#{} at {:#x} view {}.{} {}", p.image, p.address, p.view,
                                       p.generation, p.format);
        if (p.format != p.image_format) {
            text += fmt::format(" (image is {})", p.image_format);
        }
        text += fmt::format(" {}x{}", p.width, p.height);
        if (p.range != SubresourceRange{}) {
            text += fmt::format(" level {}+{} layer {}+{}", p.range.base.level,
                                p.range.extent.levels, p.range.base.layer, p.range.extent.layers);
        }
        return text + fmt::format(" write {}", p.written);
    }

    [[nodiscard]] static std::string Reasons(u64 bits) {
        std::string text;
        for (u32 i = 0; i < static_cast<u32>(Why::Count); ++i) {
            if ((bits >> i) & 1) {
                text += fmt::format("{}{}", text.empty() ? "" : "; ", WhyText(static_cast<Why>(i)));
            }
        }
        return text.empty() ? "none" : text;
    }

    void List(std::vector<std::string>& lines, u64 frame, u64 present, const char* cause) const {
        lines.push_back(fmt::format(
            "Early look, frame {} (present {}, {}): breaks: {}. Open: {}. Notes: {}. {} passes, {} "
            "draws into the scene before the fog, {} after it, {} interface draws after the final one",
            frame, present, cause, Reasons(why & Breaks), Reasons(why & Open),
            Reasons(why & ~(Breaks | Open)), passes, before_fog, lights, interface_draws));
        for (size_t i = 0; i < camera_count; ++i) {
            const CameraSeen& c = cameras[i];
            lines.push_back(fmt::format(
                "Early look {}: camera {} from pass {}, {} draws{}: {}; matrix {:.4f} {:.4f} {:.4f} "
                "{:.4f}, {} the last frame's",
                frame, i + 1, c.first, c.draws, c.taken ? ", today's" : "", Text(c.picture),
                c.current[0], c.current[1], c.current[2], c.current[3],
                std::ranges::equal(c.current, c.previous) ? "equal to" : "other than"));
        }
        for (size_t i = 0; i < noted_count; ++i) {
            lines.push_back(fmt::format("Early look {}: {}", frame, Line(noted[i])));
        }
        if (shown_other.known) {
            lines.push_back(
                fmt::format("Early look {}: handed over: {}", frame, Text(shown_other)));
        } else if (shown) {
            lines.push_back(
                fmt::format("Early look {}: handed over: this frame's final image", frame));
        }
    }

    [[nodiscard]] static std::string Line(const Noted& n) {
        constexpr std::array roles{"", " FOG", " TONE MAPPING", " FINAL"};
        constexpr std::array whats{"draw", "dispatch", "clear", "blit"};
        if (n.what == Noted::What::Unseen) {
            return fmt::format("before pass {}: changed between passes: {}", n.at + 1,
                               Text(n.targets[0].picture));
        }
        if (n.what == Noted::What::Late) {
            return fmt::format("pass {} LATE {} {}: colour {}; depth {}; target {}", n.at,
                               n.vertex != 0 ? "DLSS" : "FSR",
                               n.program != 0 ? "queued" : "declined", Text(n.reads[0].picture),
                               Text(n.reads[1].picture), Text(n.targets[0].picture));
        }
        std::string text =
            fmt::format("pass {}{}{} {:016x}/{:016x}", n.at,
                        n.times > 1 ? fmt::format("-{} ({} times)", n.last, n.times) : "",
                        roles[static_cast<size_t>(n.role)], n.vertex, n.program);
        text += fmt::format(" {}", whats[static_cast<size_t>(n.what)]);
        if (n.what == Noted::What::Draw) {
            text += fmt::format(" of {}, viewport {},{} {}x{}{}", n.elements, n.viewport[0],
                                n.viewport[1], n.viewport[2], n.viewport[3],
                                n.scissor ? ", scissor" : "");
        }
        for (u32 i = 0; i < n.target_count; ++i) {
            const Pass::Target& t = n.targets[i];
            text += fmt::format("; {} {}", t.writes ? "into" : "bound", Text(t.picture));
            if (t.blends) {
                text += fmt::format(" blended {:#x}/{:#x}", t.source, t.dest);
            }
        }
        if (n.depth.known) {
            text += fmt::format("; depth {}{} {}", n.tests_depth ? "tested" : "bound",
                                n.writes_depth ? ", WRITTEN" : "", Text(n.depth));
        }
        for (u32 i = 0; i < n.read_count; ++i) {
            const Pass::Read& r = n.reads[i];
            text += fmt::format("; reads {}:{} {}", r.stage, r.place, Text(r.picture));
        }
        if (n.more_reads != 0) {
            text += fmt::format("; and {} other textures", n.more_reads);
        }
        return text;
    }

    /// The window's two lines; a new window begins.
    constexpr void Summarize(std::vector<std::string>& lines) {
        Summary(lines);
        end_frame = window.last_frame;
        window = {};
        for (Place& place : seen_places) {
            place.times = 0;
        }
    }

    [[nodiscard]] std::string Counts(Why from, Why to) const {
        std::string text;
        for (u32 i = static_cast<u32>(from); i < static_cast<u32>(to); ++i) {
            if (window.why[i] != 0) {
                text += fmt::format("{}{} {}", text.empty() ? "" : "; ", window.why[i],
                                    WhyText(static_cast<Why>(i)));
            }
        }
        return text.empty() ? "none" : text;
    }

    void Summary(std::vector<std::string>& lines) const {
        const Window& w = window;
        lines.push_back(fmt::format(
            "Early look, frames {} to {}, presents {} to {}, present minus frame {} to {}: {} without "
            "a scene camera, {} with exactly one fog on the camera's image. Judged: frames {} to {}, "
            "presents {} to {}, {} with a camera, {} without a break, {} whole from fog to handover; "
            "breaks: {}",
            w.first_frame, w.last_frame, w.first_present, w.last_present, w.least_ahead,
            w.most_ahead, w.no_camera, w.one_fog, w.judged_first, w.judged_last,
            w.judged_first_present, w.judged_last_present, w.judged, w.unbroken, w.whole,
            Counts(Why::NoFog, Why::FirstOpen)));
        std::string inputs;
        for (const Input& input : w.inputs) {
            if (input.frames != 0) {
                constexpr std::array kinds{"an image nobody seen made", "the image made",
                                           "another image of the memory written"};
                inputs += fmt::format("{}{} x {}", inputs.empty() ? "" : ", ", input.frames,
                                      kinds[input.kind]);
                if (input.kind != 0) {
                    inputs += fmt::format(" by {:016x}", input.writer);
                }
                inputs += fmt::format(" ({})", input.image_format);
            }
        }
        std::string places;
        for (const Place& place : seen_places) {
            if (place.times != 0) {
                places += fmt::format("{}{} x {:016x} at {}:{}", places.empty() ? "" : ", ",
                                      place.times, place.program, place.stage, place.place);
            }
        }
        lines.push_back(fmt::format(
            "Early look, same frames, open: {}. Notes: {}. Draws into the scene after the fog: {} in "
            "all, {} at most in a frame, {} opaque; depth written {} times. The late upscale read: {}. "
            "Picture bound: {}. Handed over {}: {} this frame's final image, {} / {} / {} / {} of 1 / 2 "
            "/ 3 / 4 or more frames before, {} again, {} the same image written since, {} another "
            "image; {} frames without a handover",
            Counts(Why::FirstOpen, Why::FirstNote), Counts(Why::FirstNote, Why::Count), w.lights,
            w.most_lights, w.opaque, w.depth_draws, inputs.empty() ? "nothing" : inputs,
            places.empty() ? "nowhere" : places, w.presents, w.age[0], w.age[1], w.age[2], w.age[3],
            w.age[4], w.again, w.rewritten, w.other_presents, w.silent));
    }

    void End(std::vector<std::string>& lines, u64 last) const {
        lines.push_back(fmt::format("Early look, END after frame {}: {} frames seen, the last {} not "
                                    "judged",
                                    last, ended, (std::min<u64>)(ended, JudgeAfter)));
    }

    constexpr void ResetFrame() {
        scene = {};
        final_picture = {};
        shown_other = {};
        shown = false;
        handed = 0;
        stage = Stage::Nothing;
        here = None;
        todays = None;
        why = 0;
        late_tick = 0;
        followed_count = noted_count = camera_count = fog_depth_count = 0;
        passes = before_fog = lights = opaque_draws = depth_draws = interface_draws = 0;
        fog_count = fogs_elsewhere = tones = lates = finals = 0;
    }

    // This frame.
    Picture scene; ///< what today's camera was taken from
    Picture final_picture;
    Picture shown_other;
    bool shown{};
    u32 handed{};
    Stage stage{};
    size_t here{None};   ///< the followed picture that is the scene now
    size_t todays{None}; ///< the camera today's tracker took
    u64 why{};
    u64 late_tick{};
    size_t followed_count{};
    size_t noted_count{};
    size_t camera_count{};
    size_t fog_depth_count{};
    u32 passes{};
    u32 before_fog{};
    u32 lights{};
    u32 opaque_draws{};
    u32 depth_draws{};
    u32 interface_draws{};
    u32 fog_count{};
    u32 fogs_elsewhere{};
    u32 tones{};
    u32 lates{};
    u32 finals{};
    std::array<Followed, 24> followed{};
    std::array<Picture, 4> fog_depths{};
    std::array<CameraSeen, 8> cameras{};
    std::array<Noted, 96> noted{};

    // Over frames.
    std::array<Verdict, JudgeAfter> recent{};
    std::array<Place, 8> seen_places{};
    u64 ended{};
    u64 end_frame{};
    u64 camera_frames{};
    u64 camera_gap{};
    std::optional<u64> after_gap;
    u64 listed{}; ///< reasons a list showed or a warm frame had
    u32 first_lists{};
    u32 gap_lists{};
    u32 reason_lists{};
    Window window;
};

} // namespace VideoCommon
