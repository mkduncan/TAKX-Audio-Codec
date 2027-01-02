// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#ifndef TAKX_FRAME_QUEUE_HPP
#define TAKX_FRAME_QUEUE_HPP

#include "takx/worker_pool.hpp"
#include "takx_codec_internal.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <future>
#include <memory>
#include <vector>

namespace takx::codec_detail {

    // One frame of a stream: its samples, and those before the lossy step when a correction file is written.
    struct FrameInput {
        std::vector<uint8_t> pcm;
        std::vector<uint8_t> original_pcm;
        uint64_t start_sample = 0;
        int n_samples = 0;
    };

    // Encodes the frames of one stream, on several threads if wanted, and returns them in their order.
    //
    // Most presets have a short search beside the full one. It takes a good half of the time and finds nearly the same
    // size for most music. Every 16th frame is encoded both ways to notice the rest: when the full search pays there,
    // the 15 frames after it get it too. These 16 frames are one unit of work. What is chosen for them depends on their
    // samples alone and never on the number of threads.
    class FrameQueue {
      public:
        // `cfg` must outlive the queue.
        FrameQueue(const TakxConfig &cfg, SampleFormat format, int channels, int threads);
        ~FrameQueue();
        FrameQueue(const FrameQueue &) = delete;
        FrameQueue &operator=(const FrameQueue &) = delete;

        void push(FrameInput frame);
        void finish(); // after the last frame

        [[nodiscard]] bool empty() const noexcept { return slots_.empty(); }
        // True when a frame has to be taken out before the next one is pushed.
        [[nodiscard]] bool full() const noexcept { return slots_.size() >= capacity_; }
        EncodedFrameJobResult pop();

      private:
        using Result = EncodedFrameJobResult;

        struct Group {
            std::shared_future<Result> brief; // the first frame of the group, with the short search
            std::shared_future<Result> thorough;
            uint64_t smallest_gain = 0;
            [[nodiscard]] bool is_known() const;
            [[nodiscard]] bool full_search_pays() const;
        };

        struct Slot {
            std::shared_ptr<const FrameInput> input; // until the frame is given to a thread
            std::shared_ptr<const Group> group;
            bool is_first = false; // of its group
            std::future<Result> result;
        };

        [[nodiscard]] Result encode(const FrameInput &in, bool short_search, bool with_correction) const;
        template <typename Job> std::future<Result> start(const Job &job);
        void start_frame(Slot &slot);
        void start_waiting_frames();

        const TakxConfig &cfg_;
        SampleFormat format_;
        int channels_;
        bool has_short_search_;
        size_t capacity_ = 1u;
        uint64_t frames_ = 0;
        std::shared_ptr<const Group> group_;
        std::deque<Slot> slots_;
        size_t waiting_ = 0; // frames at the end of `slots_` that no thread has yet
        std::atomic<bool> stopped_{false};
        std::unique_ptr<takx::WorkerPool> pool_; // the last member, so that its threads end before the others go
    };

} // namespace takx::codec_detail

#endif // TAKX_FRAME_QUEUE_HPP
