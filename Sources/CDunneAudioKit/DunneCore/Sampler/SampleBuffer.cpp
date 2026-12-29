// Copyright AudioKit. All Rights Reserved.

#include "SampleBuffer.h"
#include "SampleStream.h"

namespace DunneCore
{

    SampleBuffer::SampleBuffer()
    : samples(0)
    , channelCount(0)
    , sampleCount(0)
    , startPoint(0.0f)
    , endPoint(0.0f)
    , isLooping(false)
    , loopStartPoint(0.0f)
    , loopEndPoint(0.0f)
    {
    }
    
    SampleBuffer::~SampleBuffer()
    {
        deinit();
    }
    
    void SampleBuffer::init(float sampleRate, int channelCount, int sampleCount)
    {
        this->sampleRate = sampleRate;
        this->sampleCount = sampleCount;
        this->channelCount = channelCount;
        // Own a fresh array via shared_ptr with an array deleter (C++14-compatible).
        sampleHolder = std::shared_ptr<float>(new float[channelCount * sampleCount],
                                              std::default_delete<float[]>());
        samples = sampleHolder.get();
        loopStartPoint = startPoint = 0.0f;
        loopEndPoint = endPoint = (float)(sampleCount - 1);
    }

    void SampleBuffer::setShared(std::shared_ptr<float> data, float sampleRate, int channelCount, int sampleCount)
    {
        this->sampleRate = sampleRate;
        this->sampleCount = sampleCount;
        this->channelCount = channelCount;
        // Reference the shared array; no allocation, no copy. The shared_ptr keeps the data
        // alive for as long as this buffer (or the cache, or any other buffer) needs it.
        sampleHolder = data;
        samples = data.get();
        loopStartPoint = startPoint = 0.0f;
        loopEndPoint = endPoint = (float)(sampleCount - 1);
    }

    void SampleBuffer::setStream(std::shared_ptr<const StreamSource> source)
    {
        sampleHolder.reset();
        samples = 0;
        stream = source;
        sampleRate = source->sampleRate;
        sampleCount = source->sampleCount;
        channelCount = source->channelCount;
        loopStartPoint = startPoint = 0.0f;
        loopEndPoint = endPoint = (float)(sampleCount - 1);
    }

    void SampleBuffer::deinit()
    {
        // Drop our reference; the array is freed only when the last owner (cache + all
        // buffers referencing it) is gone.
        sampleHolder.reset();
        stream.reset();
        samples = 0;
    }
    
    void SampleBuffer::setData(unsigned index, float data)
    {
        if ((int)index < channelCount * sampleCount)
        {
            samples[index] = data;
        }
    }
    
}
