// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#include "takx_frame_queue.hpp"

#include <chrono>
#include <utility>

namespace takx::codec_detail {

    namespace {
        constexpr uint64_t kGroupFrames = 16u;
        constexpr uint64_t kGainUnits = 10000u;

        bool has_short_search(const TakxConfig &cfg, SampleFormat format) noexcept {
            return cfg.preset >= 1 && format != SampleFormat::Float32 && format != SampleFormat::Float64 &&
                   cfg.decode_complexity_lambda <= 0.0;
        }

        // What the full search must save in the first frame of a group, in units of 0.01%.
        uint64_t smallest_gain(const TakxConfig &cfg) noexcept {
            return cfg.preset >= 4 ? 10u : 30u;
        }

        void push_frame_position(std::vector<uint8_t> &out, const FrameInput &in, size_t payload_size) {
            out.reserve(12u + payload_size);
            rans::push_u64_le(out, in.start_sample);
            rans::push_u32_le(out, static_cast<uint32_t>(in.n_samples));
        }
    } // namespace

    bool FrameQueue::Group::is_known() const {
        constexpr std::chrono::seconds kNoWait{0};
        return brief.wait_for(kNoWait) == std::future_status::ready &&
               thorough.wait_for(kNoWait) == std::future_status::ready;
    }

    bool FrameQueue::Group::full_search_pays() const {
        return thorough.get().chunk_payload.size() * kGainUnits <
               brief.get().chunk_payload.size() * (kGainUnits - smallest_gain);
    }

    FrameQueue::FrameQueue(const TakxConfig &cfg, SampleFormat format, int channels, int threads)
        : cfg_(cfg), format_(format), channels_(channels), has_short_search_(has_short_search(cfg, format)) {
        if (threads > 1) {
            size_t const count = static_cast<size_t>(threads);
            pool_ = std::make_unique<takx::WorkerPool>(count);
            // The first frame of a group is encoded before the other 15 of the group in front of it.
            capacity_ = count * 2u + (has_short_search_ ? static_cast<size_t>(kGroupFrames) : 0u);
        }
    }

    FrameQueue::~FrameQueue() {
        stopped_ = true; // after an error: frames that no thread has begun are not encoded
    }

    FrameQueue::Result FrameQueue::encode(const FrameInput &in, bool short_search, bool with_correction) const {
        Result out;
        if (stopped_) return out;
        out.start_sample = in.start_sample;
        out.n_samples = static_cast<uint32_t>(in.n_samples);
        std::vector<uint8_t> const frame =
            encode_pcm_frame(in.pcm.data(), format_, channels_, in.n_samples, cfg_, short_search, &out.stats);
        push_frame_position(out.chunk_payload, in, frame.size());
        out.chunk_payload.insert(out.chunk_payload.end(), frame.begin(), frame.end());
        if (with_correction && !in.original_pcm.empty()) {
            std::vector<uint8_t> const correction = encode_correction_payload(
                in.original_pcm.data(), in.pcm.data(), format_, channels_, in.n_samples, cfg_.preset);
            push_frame_position(out.corr_chunk_payload, in, correction.size());
            out.corr_chunk_payload.insert(out.corr_chunk_payload.end(), correction.begin(), correction.end());
        }
        return out;
    }

    template <typename Job> std::future<FrameQueue::Result> FrameQueue::start(const Job &job) {
        if (pool_ != nullptr) return pool_->submit(job);
        std::promise<Result> done;
        done.set_value(job());
        return done.get_future();
    }

    void FrameQueue::start_frame(Slot &slot) {
        slot.result = start([this, input = slot.input, group = slot.group]() {
            if (group == nullptr) return encode(*input, false, true);
            if (group->is_known()) return encode(*input, !group->full_search_pays(), true);
            // The first frame of the group is not ready yet: begin with what is most likely.
            Result brief = encode(*input, true, true);
            return group->full_search_pays() ? encode(*input, false, true) : brief;
        });
        slot.input.reset();
    }

    void FrameQueue::start_waiting_frames() {
        for (; waiting_ > 0u; --waiting_) start_frame(slots_[slots_.size() - waiting_]);
    }

    void FrameQueue::push(FrameInput frame) {
        auto const input = std::make_shared<const FrameInput>(std::move(frame));
        bool const is_first = has_short_search_ && frames_ % kGroupFrames == 0u;
        ++frames_;
        if (is_first) {
            auto const group = std::make_shared<Group>();
            group->smallest_gain = smallest_gain(cfg_);
            group->thorough = start([this, input]() { return encode(*input, false, true); }).share();
            group->brief = start([this, input]() { return encode(*input, true, false); }).share();
            group_ = group;
            start_waiting_frames();
            slots_.push_back(Slot{nullptr, group_, true, {}});
            return;
        }
        slots_.push_back(Slot{input, group_, false, {}});
        if (pool_ != nullptr && has_short_search_) {
            ++waiting_;
        } else {
            start_frame(slots_.back());
        }
    }

    void FrameQueue::finish() {
        start_waiting_frames();
    }

    EncodedFrameJobResult FrameQueue::pop() {
        Slot slot = std::move(slots_.front());
        slots_.pop_front();
        if (!slot.is_first) return slot.result.get();
        const Result &brief = slot.group->brief.get();
        const Result &thorough = slot.group->thorough.get();
        Result best = thorough.chunk_payload.size() < brief.chunk_payload.size() ? thorough : brief;
        best.corr_chunk_payload = thorough.corr_chunk_payload;
        best.stats.enc_work = brief.stats.enc_work;
        best.stats.enc_work += thorough.stats.enc_work;
        return best;
    }

} // namespace takx::codec_detail
