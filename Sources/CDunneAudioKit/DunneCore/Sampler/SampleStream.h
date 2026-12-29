// Copyright AudioKit. All Rights Reserved.

#pragma once
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

// Plays WavPack samples that stay compressed in RAM.
//
//   StreamSource   one compressed file, plus its first kHeadFrames already decoded so a note can
//                  start at once. Immutable after loading; shared between samplers.
//   VoiceStream    one voice's ring buffer. The audio thread reads it, the decoder thread fills it.
//   SampleStreamer owns a VoiceStream per voice and the decoder thread.
//
// The audio thread never decodes, allocates or locks. If the decoder falls behind, the voice fades
// out over a few ms, holds its position, and fades back in when data arrives.

namespace DunneCore
{
    struct StreamSource
    {
        static const int kHeadFrames = 4800; // 100 ms at 48 kHz

        std::vector<uint8_t> file;
        std::vector<int16_t> head;  // interleaved stereo (mono files are duplicated)
        int headFrames = 0;
        int sampleCount = 0;
        int channelCount = 0;       // of the file
        float sampleRate = 0.0f;
        float scale = 0.0f;         // integer sample -> float

        /// Returns null if the file can't be read or isn't integer PCM of 16 bits or fewer.
        static std::shared_ptr<const StreamSource> load(const std::string& path);
    };

    class SampleStreamer;

    class VoiceStream
    {
    public:
        static const uint32_t kRingFrames = 16384; // power of two; 341 ms at 48 kHz

        // ---- audio thread only
        void begin(const StreamSource *source);
        void end();
        const StreamSource *source() const { return src; }

        /// Interpolated stereo frame at fIndex, matching SampleBuffer::interp exactly.
        /// Returns false if the decoder is behind: the output is a faded hold of the last frame,
        /// and the caller must not advance its position.
        bool read(double fIndex, float gain, float *left, float *right);

        /// Call after each batch of reads: frames before this one are no longer needed.
        void consumedTo(double fIndex);

    private:
        friend class SampleStreamer;
        SampleStreamer *owner = nullptr;
        std::vector<int16_t> ring;

        // audio thread state
        const StreamSource *src = nullptr;
        uint32_t gen = 0;           // increments per begin/end, so stale ring data is ignored
        uint32_t limit = 0;         // frames before this are readable
        float fade = 1.0f, lastLeft = 0.0f, lastRight = 0.0f;
        bool starving = false;
        void refreshLimit();
        void request(const StreamSource *source);

        // shared; positions are packed as generation << 32 | frame
        std::atomic<const StreamSource *> reqSource{nullptr};
        std::atomic<uint32_t> reqGen{0};
        std::atomic<uint64_t> readPos{0}, writePos{0};

        // decoder thread state
        struct Decoder;
        std::unique_ptr<Decoder> decoder;
    };

    class SampleStreamer
    {
    public:
        explicit SampleStreamer(int voiceCount);
        ~SampleStreamer();  // joins the decoder thread; no voice may be rendering
        VoiceStream *voice(int i) { return voices[i].get(); }

        /// How many times any voice ran out of decoded data, since launch.
        static std::atomic<uint32_t> underrunCount;
        /// For rendering faster than realtime: wait for the decoder instead of fading.
        static std::atomic<bool> offline;

    private:
        friend class VoiceStream;
        struct Worker;
        void wake();
        std::vector<std::unique_ptr<VoiceStream>> voices;
        std::unique_ptr<Worker> worker;
    };
}
