// Copyright AudioKit. All Rights Reserved.

#pragma once
#include <memory>

namespace DunneCore
{

    struct StreamSource;

    // SampleBuffer represents an array of sample data, which can be addressed with a real-valued
    // "index" via linear interpolation.

    struct SampleBuffer
    {
        // Raw, non-owning view used on the audio/render thread. Always points at
        // sampleHolder.get() while sampleHolder is set (or null).
        float *samples;
        // Owns the decoded float array. A shared_ptr (with an array deleter, so this compiles
        // under C++14) lets multiple SampleBuffers — and a path-keyed decode cache — reference
        // the SAME decoded array, so a sample loaded once is never copied or decoded again.
        std::shared_ptr<float> sampleHolder;
        // Set instead of sampleHolder when the sample stays compressed and is decoded during
        // playback; samples is then null, and voices read through a VoiceStream.
        std::shared_ptr<const StreamSource> stream;
        float sampleRate;
        int channelCount;
        int sampleCount;
        float startPoint, endPoint;
        bool isLooping;
        float loopStartPoint, loopEndPoint;
        float noteFrequency;

        SampleBuffer();
        ~SampleBuffer();

        // Allocate an owned array and fill it via setData() (used by the uncompressed path).
        void init(float sampleRate, int channelCount, int sampleCount);
        // Reference an already-decoded, shared array WITHOUT copying it (used by the cache path).
        void setShared(std::shared_ptr<float> data, float sampleRate, int channelCount, int sampleCount);
        // Play from compressed data through a VoiceStream.
        void setStream(std::shared_ptr<const StreamSource> source);
        void deinit();

        void setData(unsigned index, float data);
        
        // Use double for the real-valued index, because oscillators will need the extra precision.
        inline float interp(double fIndex, float gain)
        {
            if (samples == 0 || sampleCount == 0) return 0.0f;
            
            int ri = int(fIndex);
            double f = fIndex - ri;
            int rj = ri + 1;
            
            float si = ri < sampleCount ? samples[ri] : 0.0f;
            float sj = rj < sampleCount ? samples[rj] : 0.0f;
            return (float)(gain * ((1.0 - f) * si + f * sj));
        }
        
        inline void interp(double fIndex, float *leftOutput, float *rightOutput, float gain)
        {
            if (samples == 0 || sampleCount == 0)
            {
                *leftOutput = *rightOutput = 0.0f;
                return;
            }
            if (channelCount == 1)
            {
                *leftOutput = *rightOutput = interp(fIndex, gain);
                return;
            }
            
            int ri = int(fIndex);
            double f = fIndex - ri;
            int rj = ri + 1;
            
            float si = ri < sampleCount ? samples[ri] : 0.0f;
            float sj = rj < sampleCount ? samples[rj] : 0.0f;
            *leftOutput = (float)(gain * ((1.0 - f) * si + f * sj));
            si = ri < sampleCount ? samples[sampleCount + ri] : 0.0f;
            sj = rj < sampleCount ? samples[sampleCount + rj] : 0.0f;
            *rightOutput = (float)(gain * ((1.0f - f) * si + f * sj));
        }
    };
    
    // KeyMappedSampleBuffer is a derived version with added MIDI note-number and velocity ranges
    struct KeyMappedSampleBuffer : public SampleBuffer
    {
        // Any of these members may be negative, meaning "no value assigned"
        int noteNumber;     // closest MIDI note-number to this sample's frequency (noteFrequency)
        int minimumNoteNumber, maximumNoteNumber;     // bounding note numbers for mapping
        int minimumVelocity, maximumVelocity;       // min/max MIDI velocities for mapping
    };

}
