// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#include "takx/det_math.hpp"
#include "takx/takx_rans.hpp"
#include "takx_frame_queue.hpp"
#include "test_harness.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

    using takx::codec_detail::EncodedFrameJobResult;
    using takx::codec_detail::FrameInput;
    using takx::codec_detail::FrameQueue;

    constexpr int kSamples = 2048; // of a frame
    constexpr int kFrames = 38;    // two whole groups, and the start of a third

    // 16-bit stereo. From frame 16 to 31 it is a slow wave with very little noise, which the full search codes better:
    // it also tries the differences of the samples, and fits that do not need a window.
    std::vector<FrameInput> make_frames() {
        std::vector<FrameInput> frames;
        uint32_t seed = 12345u;
        double walk = 0.0, speed = 0.0;
        for (int f = 0; f < kFrames; ++f) {
            FrameInput in;
            in.start_sample = static_cast<uint64_t>(f) * static_cast<uint64_t>(kSamples);
            in.n_samples = kSamples;
            for (int i = 0; i < kSamples; ++i) {
                seed = seed * 1664525u + 1013904223u;
                double const noise = static_cast<double>(seed >> 16) / 65536.0 - 0.5;
                double const t = static_cast<double>(f * kSamples + i);
                double left = 0.0, right = 0.0;
                if (f / 16 == 1) {
                    speed = 0.995 * speed + 6.0 * noise;
                    walk = 0.999 * walk + speed;
                    left = walk;
                    right = 0.5 * walk + 20.0 * noise;
                } else {
                    left = 6000.0 * takx::det::det_sin(std::fmod(t * 0.0713, 2.0 * takx::det::kPi)) + 900.0 * noise;
                    right = 3000.0 * takx::det::det_sin(std::fmod(t * 0.0411, 2.0 * takx::det::kPi)) - 700.0 * noise;
                }
                for (double const v : {left, right}) {
                    auto const s = static_cast<uint16_t>(
                        static_cast<int16_t>(std::clamp<long long>(std::llround(v), -32768, 32767)));
                    in.pcm.push_back(static_cast<uint8_t>(s & 0xFFu));
                    in.pcm.push_back(static_cast<uint8_t>(s >> 8));
                }
            }
            frames.push_back(std::move(in));
        }
        return frames;
    }

    std::vector<EncodedFrameJobResult> encode_all(const std::vector<FrameInput> &frames, const takx::TakxConfig &cfg,
                                                  int threads) {
        FrameQueue queue(cfg, takx::SampleFormat::Int16, 2, threads);
        std::vector<EncodedFrameJobResult> out;
        for (const FrameInput &in : frames) {
            queue.push(in);
            while (queue.full()) out.push_back(queue.pop());
        }
        queue.finish();
        while (!queue.empty()) out.push_back(queue.pop());
        return out;
    }

    // The payload of a frame as `encode_all` returns it
    std::vector<uint8_t> encode_one(const FrameInput &in, const takx::TakxConfig &cfg, bool short_search) {
        std::vector<uint8_t> out;
        takx::rans::push_u64_le(out, in.start_sample);
        takx::rans::push_u32_le(out, static_cast<uint32_t>(in.n_samples));
        std::vector<uint8_t> const frame = takx::codec_detail::encode_pcm_frame(
            in.pcm.data(), takx::SampleFormat::Int16, 2, in.n_samples, cfg, short_search, nullptr);
        out.insert(out.end(), frame.begin(), frame.end());
        return out;
    }

} // namespace

// The first frame of each group is encoded both ways, and decides for the group alone.
TEST_CASE("FrameQueue_ShortSearchWithFullSearchAsItsGuard") {
    std::vector<FrameInput> const frames = make_frames();
    takx::TakxConfig cfg;
    for (int const preset : {1, 2}) {
        cfg.preset = preset;
        std::vector<EncodedFrameJobResult> const got = encode_all(frames, cfg, 1);
        CHECK_EQ(got.size(), frames.size());
        int full_groups = 0;
        bool needs_full = false;
        std::string gains;
        for (size_t f = 0; f < frames.size(); ++f) {
            std::vector<uint8_t> const brief = encode_one(frames[f], cfg, true);
            std::vector<uint8_t> const thorough = encode_one(frames[f], cfg, false);
            if (f % 16u == 0u) {
                needs_full = thorough.size() * 1000u < brief.size() * 997u;
                full_groups += needs_full ? 1 : 0;
                gains += " " + std::to_string(brief.size()) + "/" + std::to_string(thorough.size());
                CHECK(got[f].chunk_payload == (thorough.size() < brief.size() ? thorough : brief));
            } else {
                CHECK(got[f].chunk_payload == (needs_full ? thorough : brief));
            }
            CHECK_EQ(got[f].start_sample, frames[f].start_sample);
        }
        if (full_groups < 1 || full_groups > 2) {
            throw std::runtime_error("-p" + std::to_string(preset) + ": " + std::to_string(full_groups) +
                                     " of 3 groups took the full search; the test needs both choices. Bytes:" + gains);
        }
    }
}

TEST_CASE("FrameQueue_SameBytesWithAnyNumberOfThreads") {
    std::vector<FrameInput> const frames = make_frames();
    takx::TakxConfig cfg;
    for (int const preset : {0, 1, 2}) {
        cfg.preset = preset;
        std::vector<EncodedFrameJobResult> const one = encode_all(frames, cfg, 1);
        for (int const threads : {2, 3, 8, 40}) {
            std::vector<EncodedFrameJobResult> const more = encode_all(frames, cfg, threads);
            CHECK_EQ(more.size(), one.size());
            for (size_t f = 0; f < one.size(); ++f) {
                CHECK(more[f].chunk_payload == one[f].chunk_payload);
                CHECK_EQ(more[f].start_sample, one[f].start_sample);
                CHECK(more[f].stats.enc_work == one[f].stats.enc_work);
            }
        }
    }
}

TEST_CASE("FrameQueue_ErrorsArriveAndTheQueueEnds") {
    std::vector<FrameInput> frames = make_frames();
    frames.resize(20);
    frames[3].n_samples = 0; // no such frame can be encoded
    takx::TakxConfig cfg;
    cfg.preset = 1;
    for (int const threads : {1, 4}) {
        bool failed = false;
        try {
            (void)encode_all(frames, cfg, threads);
        } catch (const std::exception &) {
            failed = true;
        }
        CHECK(failed);
    }
    // Frames that nobody takes out
    FrameQueue queue(cfg, takx::SampleFormat::Int16, 2, 4);
    for (size_t f = 4; f < 20 && !queue.full(); ++f) queue.push(frames[f]);
}
