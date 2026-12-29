// Copyright AudioKit. All Rights Reserved.

#include "SampleStream.h"
#include "wavpack.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <dispatch/dispatch.h>
#include <pthread.h>
#include <thread>
#include <unistd.h>

namespace DunneCore
{
    static const int kDecodeFrames = 512;       // decoded per step
    static const float kFadeStep = 1.0f / 240;  // 5 ms at 48 kHz

    static inline uint64_t pack(uint32_t gen, uint32_t frame) { return (uint64_t)gen << 32 | frame; }
    static inline uint32_t genOf(uint64_t p) { return (uint32_t)(p >> 32); }
    static inline uint32_t frameOf(uint64_t p) { return (uint32_t)p; }

    // ---------------------------------------------------------------- WavPack from memory

    struct WavPackReader
    {
        const std::vector<uint8_t> *file = nullptr;
        int64_t pos = 0;
        WavpackContext *wpc = nullptr;

        ~WavPackReader() { close(); }
        void close() { if (wpc) WavpackCloseFile(wpc); wpc = nullptr; }

        bool open(const std::vector<uint8_t>& f)
        {
            close();
            file = &f;
            pos = 0;
            char err[100];
            wpc = WavpackOpenFileInputEx64(&callbacks, this, nullptr, err, OPEN_2CH_MAX, 0);
            return wpc != nullptr;
        }

        /// Decode up to kDecodeFrames as interleaved stereo; returns frames decoded.
        int decode(int16_t *out, int frames)
        {
            int32_t tmp[kDecodeFrames * 2];
            int got = (int)WavpackUnpackSamples(wpc, tmp, frames);
            bool mono = WavpackGetReducedChannels(wpc) == 1;
            for (int i = 0; i < got; i++)
            {
                out[2 * i] = (int16_t)tmp[mono ? i : 2 * i];
                out[2 * i + 1] = (int16_t)tmp[mono ? i : 2 * i + 1];
            }
            return got;
        }

        static WavPackReader *me(void *id) { return (WavPackReader *)id; }
        static int32_t readBytes(void *id, void *data, int32_t n)
        {
            WavPackReader *r = me(id);
            n = (int32_t)std::max<int64_t>(0, std::min<int64_t>(n, (int64_t)r->file->size() - r->pos));
            memcpy(data, r->file->data() + r->pos, n);
            r->pos += n;
            return n;
        }
        static int64_t getPos(void *id) { return me(id)->pos; }
        static int64_t getLength(void *id) { return (int64_t)me(id)->file->size(); }
        static int setPosRel(void *id, int64_t delta, int mode)
        {
            int64_t base = mode == SEEK_SET ? 0 : mode == SEEK_CUR ? getPos(id) : getLength(id);
            if (base + delta < 0 || base + delta > getLength(id)) return -1;
            me(id)->pos = base + delta;
            return 0;
        }
        static int setPosAbs(void *id, int64_t p) { return setPosRel(id, p, SEEK_SET); }
        static int pushBack(void *id, int c) { if (me(id)->pos == 0) return EOF; me(id)->pos--; return c; }
        static int canSeek(void *) { return 1; }
        static WavpackStreamReader64 callbacks;
    };

    WavpackStreamReader64 WavPackReader::callbacks = {
        readBytes, nullptr, getPos, setPosAbs, setPosRel, pushBack, getLength, canSeek, nullptr, nullptr
    };

    // ---------------------------------------------------------------- StreamSource

    std::shared_ptr<const StreamSource> StreamSource::load(const std::string& path)
    {
        auto s = std::make_shared<StreamSource>();
        FILE *f = fopen(path.c_str(), "rb");
        if (!f) return nullptr;
        fseek(f, 0, SEEK_END);
        long size = ftell(f);
        rewind(f);
        s->file.resize(size > 0 ? size : 0);
        bool ok = fread(s->file.data(), 1, s->file.size(), f) == s->file.size();
        fclose(f);

        WavPackReader r;
        if (!ok || !r.open(s->file)) return nullptr;
        int bits = WavpackGetBitsPerSample(r.wpc);
        int64_t count = WavpackGetNumSamples64(r.wpc);
        if ((WavpackGetMode(r.wpc) & MODE_FLOAT) || bits > 16 || count <= 0 || count > INT32_MAX) return nullptr;

        s->sampleCount = (int)count;
        s->channelCount = WavpackGetReducedChannels(r.wpc);
        s->sampleRate = (float)WavpackGetSampleRate(r.wpc);
        s->scale = 1.0f / (1 << (bits - 1));
        s->headFrames = std::min((int)kHeadFrames, s->sampleCount);
        s->head.resize(s->headFrames * 2);
        for (int done = 0; done < s->headFrames; )
        {
            int got = r.decode(&s->head[done * 2], std::min(kDecodeFrames, s->headFrames - done));
            if (got <= 0) return nullptr;
            done += got;
        }
        return s;
    }

    // ---------------------------------------------------------------- VoiceStream, audio thread

    void VoiceStream::request(const StreamSource *source)
    {
        src = source;
        gen++;
        readPos.store(pack(gen, 0), std::memory_order_release);
        reqSource.store(source, std::memory_order_release);
        reqGen.store(gen); // seq_cst: pairs with the idle flag in wake()
        owner->wake();
    }

    void VoiceStream::begin(const StreamSource *source)
    {
        request(source);
        limit = source->headFrames;
        fade = 1.0f;
        lastLeft = lastRight = 0.0f;
        starving = false;
    }

    void VoiceStream::end()
    {
        if (src) request(nullptr);
    }

    void VoiceStream::refreshLimit()
    {
        uint64_t w = writePos.load(std::memory_order_acquire);
        if (genOf(w) == gen) limit = std::max(limit, frameOf(w));
    }

    bool VoiceStream::read(double fIndex, float gain, float *left, float *right)
    {
        const uint32_t count = src->sampleCount;
        uint32_t ri = (uint32_t)fIndex, rj = ri + 1;
        double f = fIndex - ri;
        uint32_t need = std::min(rj, count - 1);

        if (need >= limit)
        {
            refreshLimit();
            while (need >= limit && SampleStreamer::offline.load(std::memory_order_relaxed))
            {
                consumedTo(fIndex);
                owner->wake();
                usleep(20);
                refreshLimit();
            }
            if (need >= limit)
            {
                if (!starving) SampleStreamer::underrunCount.fetch_add(1, std::memory_order_relaxed);
                starving = true;
                fade = std::max(0.0f, fade - kFadeStep);
                *left = gain * fade * lastLeft;
                *right = gain * fade * lastRight;
                return false;
            }
        }
        starving = false;

        const uint32_t headFrames = src->headFrames;
        static const int16_t silence[2] = { 0, 0 };
        auto at = [&](uint32_t i) -> const int16_t * {
            if (i >= count) return silence;
            return i < headFrames ? &src->head[i * 2] : &ring[(i & (kRingFrames - 1)) * 2];
        };
        const int16_t *a = at(ri), *b = at(rj);
        const float scale = src->scale;
        float l0 = scale * a[0], l1 = scale * b[0], r0 = scale * a[1], r1 = scale * b[1];

        if (fade < 1.0f)
        {
            fade = std::min(1.0f, fade + kFadeStep);
            gain *= fade;
        }
        lastLeft = l1;
        lastRight = r1;
        *left = (float)(gain * ((1.0 - f) * l0 + f * l1));
        *right = (float)(gain * ((1.0 - f) * r0 + f * r1));
        return true;
    }

    void VoiceStream::consumedTo(double fIndex)
    {
        uint32_t frame = (uint32_t)fIndex;
        readPos.store(pack(gen, frame)); // seq_cst: pairs with the idle flag in wake()
        refreshLimit();
        if (limit < (uint32_t)src->sampleCount && limit < frame + kRingFrames / 2) owner->wake();
    }

    // ---------------------------------------------------------------- decoder thread

    struct VoiceStream::Decoder
    {
        const StreamSource *source = nullptr;
        uint32_t gen = 0;
        uint32_t decoded = 0;   // frames decoded so far, including the skipped head
        bool failed = false;
        WavPackReader reader;
    };

    struct SampleStreamer::Worker
    {
        std::thread thread;
        dispatch_semaphore_t semaphore = dispatch_semaphore_create(0);
        std::atomic<bool> idle{false}, quit{false};

        ~Worker() {
#if !OS_OBJECT_USE_OBJC || !__has_feature(objc_arc)
            dispatch_release(semaphore);
#endif
        }

        /// Pick up a new note, or a stop, from the audio thread.
        static void sync(VoiceStream& v)
        {
            uint32_t g = v.reqGen.load();
            VoiceStream::Decoder& d = *v.decoder;
            if (g == d.gen) return;
            // If yet another request lands between these loads, the source may be newer than g.
            // The audio thread ignores what we publish for g, and the next sync() starts over.
            d.source = v.reqSource.load(std::memory_order_acquire);
            d.gen = g;
            d.decoded = 0;
            d.failed = false;
            d.reader.close();
            if (d.source && d.source->sampleCount <= d.source->headFrames) d.source = nullptr;
            if (d.source) d.failed = !d.reader.open(d.source->file);
        }

        /// Frames buffered ahead of the audio thread, or -1 if there is no room or nothing to do.
        static int64_t lead(const VoiceStream& v)
        {
            const VoiceStream::Decoder& d = *v.decoder;
            if (!d.source || d.decoded >= (uint32_t)d.source->sampleCount) return -1;
            uint64_t r = v.readPos.load();
            if (genOf(r) != d.gen) return -1; // a newer request is on its way
            int64_t ready = std::max<uint32_t>(d.decoded, d.source->headFrames);
            // Being offline or badly late can put the reader past the head; that is urgent, not full.
            int64_t ahead = std::max<int64_t>(0, ready - frameOf(r));
            return ahead + kDecodeFrames > VoiceStream::kRingFrames ? -1 : ahead;
        }

        static void decodeStep(VoiceStream& v)
        {
            VoiceStream::Decoder& d = *v.decoder;
            const uint32_t count = d.source->sampleCount, head = d.source->headFrames;
            // Stop at the end of the head, so a step never mixes skipped and kept frames.
            uint32_t end = d.decoded < head ? head : count;
            int want = (int)std::min<uint32_t>(kDecodeFrames, end - d.decoded);
            int16_t tmp[kDecodeFrames * 2];
            int got = d.failed ? 0 : d.reader.decode(tmp, want);
            if (got <= 0) // damaged data: play silence to the end rather than stall
            {
                d.failed = true;
                memset(tmp, 0, sizeof tmp);
                got = want;
            }
            if (d.decoded >= head)
            {
                uint32_t at = d.decoded & (VoiceStream::kRingFrames - 1);
                uint32_t first = std::min<uint32_t>(got, VoiceStream::kRingFrames - at);
                memcpy(&v.ring[at * 2], tmp, first * 2 * sizeof(int16_t));
                memcpy(&v.ring[0], tmp + first * 2, (got - first) * 2 * sizeof(int16_t));
            }
            d.decoded += got;
            if (d.decoded > head) v.writePos.store(pack(d.gen, d.decoded), std::memory_order_release);
            if (d.decoded >= count) d.reader.close();
        }

        void run(SampleStreamer& s)
        {
            pthread_setname_np("DunneAudioKit sample decoder");
            pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
            while (!quit.load())
            {
                // Serve whichever voice would run dry first, until every ring is full.
                VoiceStream *next = nullptr;
                int64_t least = INT64_MAX;
                for (auto& v : s.voices)
                {
                    sync(*v);
                    int64_t n = lead(*v);
                    if (n >= 0 && n < least) { least = n; next = v.get(); }
                }
                if (next) { decodeStep(*next); continue; }

                // Announce that we're idle, then look once more, so no wake-up can be missed.
                idle.store(true);
                bool work = quit.load();
                for (auto& v : s.voices)
                    work = work || v->reqGen.load() != v->decoder->gen || lead(*v) >= 0;
                if (work && idle.exchange(false)) continue;
                dispatch_semaphore_wait(semaphore, DISPATCH_TIME_FOREVER);
            }
        }
    };

    // ---------------------------------------------------------------- SampleStreamer

    std::atomic<uint32_t> SampleStreamer::underrunCount{0};
    std::atomic<bool> SampleStreamer::offline{false};

    SampleStreamer::SampleStreamer(int voiceCount) : worker(new Worker)
    {
        for (int i = 0; i < voiceCount; i++)
        {
            voices.emplace_back(new VoiceStream);
            voices[i]->owner = this;
            voices[i]->ring.resize(VoiceStream::kRingFrames * 2);
            voices[i]->decoder.reset(new VoiceStream::Decoder);
        }
        worker->thread = std::thread([this] { worker->run(*this); });
    }

    SampleStreamer::~SampleStreamer()
    {
        worker->quit.store(true);
        wake();
        worker->thread.join();
    }

    void SampleStreamer::wake()
    {
        // Signals at most once per sleep, so this is nearly always just one atomic read.
        if (worker->idle.load() && worker->idle.exchange(false)) dispatch_semaphore_signal(worker->semaphore);
    }
}
