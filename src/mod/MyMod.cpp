// Replaces your code from loadApi() through feedInput().
// Keep your existing #includes, struct Api, globals and constants above it.

bool loadApi() {
    static std::once_flag once;

    std::call_once(once, [] {
        void *media = dlopen("libmediandk.so", RTLD_NOW | RTLD_LOCAL);
        void *audio = dlopen("libaaudio.so", RTLD_NOW | RTLD_LOCAL);

#define LOAD(field, lib, name) \
        A.field = (lib) ? reinterpret_cast<decltype(A.field)>(dlsym((lib), (name))) : nullptr

        LOAD(extractorNew, media, "AMediaExtractor_new");
        LOAD(extractorDelete, media, "AMediaExtractor_delete");
        LOAD(extractorSetDataSource, media, "AMediaExtractor_setDataSource");
        LOAD(extractorGetTrackCount, media, "AMediaExtractor_getTrackCount");
        LOAD(extractorGetTrackFormat, media, "AMediaExtractor_getTrackFormat");
        LOAD(extractorSelectTrack, media, "AMediaExtractor_selectTrack");
        LOAD(extractorReadSampleData, media, "AMediaExtractor_readSampleData");
        LOAD(extractorGetSampleTime, media, "AMediaExtractor_getSampleTime");
        LOAD(extractorAdvance, media, "AMediaExtractor_advance");
        LOAD(extractorSeekTo, media, "AMediaExtractor_seekTo");

        LOAD(formatDelete, media, "AMediaFormat_delete");
        LOAD(formatGetString, media, "AMediaFormat_getString");
        LOAD(formatGetInt32, media, "AMediaFormat_getInt32");
        LOAD(formatGetInt64, media, "AMediaFormat_getInt64");
        LOAD(formatSetInt32, media, "AMediaFormat_setInt32");

        LOAD(codecCreate, media, "AMediaCodec_createDecoderByType");
        LOAD(codecConfigure, media, "AMediaCodec_configure");
        LOAD(codecStart, media, "AMediaCodec_start");
        LOAD(codecStop, media, "AMediaCodec_stop");
        LOAD(codecDelete, media, "AMediaCodec_delete");
        LOAD(codecFlush, media, "AMediaCodec_flush");
        LOAD(codecDequeueInput, media, "AMediaCodec_dequeueInputBuffer");
        LOAD(codecGetInput, media, "AMediaCodec_getInputBuffer");
        LOAD(codecQueueInput, media, "AMediaCodec_queueInputBuffer");
        LOAD(codecDequeueOutput, media, "AMediaCodec_dequeueOutputBuffer");
        LOAD(codecGetOutput, media, "AMediaCodec_getOutputBuffer");
        LOAD(codecReleaseOutput, media, "AMediaCodec_releaseOutputBuffer");
        LOAD(codecGetOutputFormat, media, "AMediaCodec_getOutputFormat");

        gMediaApiOk =
            A.extractorNew && A.extractorDelete && A.extractorSetDataSource &&
            A.extractorGetTrackCount && A.extractorGetTrackFormat &&
            A.extractorSelectTrack && A.extractorReadSampleData &&
            A.extractorGetSampleTime && A.extractorAdvance && A.extractorSeekTo &&
            A.formatDelete && A.formatGetString && A.formatGetInt32 &&
            A.formatGetInt64 && A.formatSetInt32 && A.codecCreate &&
            A.codecConfigure && A.codecStart && A.codecStop && A.codecDelete &&
            A.codecFlush && A.codecDequeueInput && A.codecGetInput &&
            A.codecQueueInput && A.codecDequeueOutput && A.codecGetOutput &&
            A.codecReleaseOutput && A.codecGetOutputFormat;

        LOAD(audioCreateBuilder, audio, "AAudio_createStreamBuilder");
        LOAD(audioSetDirection, audio, "AAudioStreamBuilder_setDirection");
        LOAD(audioSetFormat, audio, "AAudioStreamBuilder_setFormat");
        LOAD(audioSetChannels, audio, "AAudioStreamBuilder_setChannelCount");
        LOAD(audioSetRate, audio, "AAudioStreamBuilder_setSampleRate");
        LOAD(audioSetUsage, audio, "AAudioStreamBuilder_setUsage");
        LOAD(audioSetContent, audio, "AAudioStreamBuilder_setContentType");
        LOAD(audioSetCapacity, audio, "AAudioStreamBuilder_setBufferCapacityInFrames");
        LOAD(audioOpen, audio, "AAudioStreamBuilder_openStream");
        LOAD(audioDeleteBuilder, audio, "AAudioStreamBuilder_delete");
        LOAD(audioStart, audio, "AAudioStream_requestStart");
        LOAD(audioPause, audio, "AAudioStream_requestPause");
        LOAD(audioFlush, audio, "AAudioStream_requestFlush");
        LOAD(audioWrite, audio, "AAudioStream_write");
        LOAD(audioGetFramesRead, audio, "AAudioStream_getFramesRead");
        LOAD(audioGetFramesWritten, audio, "AAudioStream_getFramesWritten");
        LOAD(audioSetBufferSize, audio, "AAudioStream_setBufferSizeInFrames");
        LOAD(audioClose, audio, "AAudioStream_close");
#undef LOAD

        // FIX: these two only exist on API 28+. No-ops keep audio working on
        // Android 8.x without callers hitting a null pointer.
        if (!A.audioSetUsage) A.audioSetUsage = [](auto, auto) {};
        if (!A.audioSetContent) A.audioSetContent = [](auto, auto) {};

        // Audio is optional: a missing AAudio symbol must not disable video.
        gAudioApiOk =
            A.audioCreateBuilder && A.audioSetDirection && A.audioSetFormat &&
            A.audioSetChannels && A.audioSetRate && A.audioSetCapacity &&
            A.audioOpen && A.audioDeleteBuilder && A.audioStart &&
            A.audioPause && A.audioFlush && A.audioWrite && A.audioClose &&
            A.audioGetFramesRead && A.audioGetFramesWritten &&
            A.audioSetBufferSize;
    });
    return gMediaApiOk;
}

struct Track {
    AMediaExtractor *extractor = nullptr;
    AMediaCodec *codec = nullptr;
    AMediaFormat *format = nullptr;
    std::string mime;
    int width = 0;
    int height = 0;
    int sampleRate = 48000;
    int channels = 2;
    bool codecStarted = false;
};

void cleanupTrack(Track &track) {
    if (track.codec) {
        if (track.codecStarted && A.codecStop) A.codecStop(track.codec);
        if (A.codecDelete) A.codecDelete(track.codec);
        track.codec = nullptr;
        track.codecStarted = false;
    }
    if (track.format) {
        if (A.formatDelete) A.formatDelete(track.format);
        track.format = nullptr;
    }
    if (track.extractor) {
        if (A.extractorDelete) A.extractorDelete(track.extractor);
        track.extractor = nullptr;
    }
}

bool openTrack(const char *kind, Track &track) {
    for (const char *path : kMoviePaths) {
        AMediaExtractor *extractor = A.extractorNew();
        if (!extractor) continue;
        if (A.extractorSetDataSource(extractor, path) != AMEDIA_OK) {
            A.extractorDelete(extractor);
            continue;
        }

        const size_t count = A.extractorGetTrackCount(extractor);
        for (size_t i = 0; i < count; ++i) {
            AMediaFormat *format = A.extractorGetTrackFormat(extractor, i);
            if (!format) continue;

            const char *mime = nullptr;
            const bool hasMime = A.formatGetString(format, "mime", &mime);
            if (!hasMime || !mime ||
                std::strncmp(mime, kind, std::strlen(kind)) != 0) {
                A.formatDelete(format);
                continue;
            }

            if (A.extractorSelectTrack(extractor, i) != AMEDIA_OK) {
                A.formatDelete(format);
                continue;
            }

            track.extractor = extractor;
            track.format = format;
            track.mime = mime;
            A.formatGetInt32(format, "width", &track.width);
            A.formatGetInt32(format, "height", &track.height);
            A.formatGetInt32(format, "sample-rate", &track.sampleRate);
            A.formatGetInt32(format, "channel-count", &track.channels);

            int64_t duration = 0;
            if (A.formatGetInt64(format, "durationUs", &duration) && duration > 0) {
                int64_t current = gDurationUs.load(std::memory_order_relaxed);
                if (current <= 0 || duration < current)
                    gDurationUs.store(duration, std::memory_order_relaxed);
            }
            return true;
        }
        A.extractorDelete(extractor);
    }
    return false;
}

bool startCodec(Track &track, bool video) {
    if (!track.format || track.mime.empty()) return false;

    auto tryCurrentFormat = [&]() -> bool {
        track.codec = A.codecCreate(track.mime.c_str());
        if (!track.codec) return false;
        if (A.codecConfigure(track.codec, track.format, nullptr, nullptr, 0) != AMEDIA_OK) {
            A.codecDelete(track.codec);
            track.codec = nullptr;
            return false;
        }
        if (A.codecStart(track.codec) != AMEDIA_OK) {
            A.codecDelete(track.codec);
            track.codec = nullptr;
            return false;
        }
        track.codecStarted = true;
        return true;
    };

    if (!video) return tryCurrentFormat();

    // Ask for standard byte-buffer YUV formats, not the old vendor/opaque
    // value. Some decoders only accept one of these two layouts.
    constexpr int requestedFormats[] = {kYuv420SemiPlanar, kYuv420Planar};
    for (int colorFormat : requestedFormats) {
        A.formatSetInt32(track.format, "color-format", colorFormat);
        if (tryCurrentFormat()) return true;
    }
    return false;
}

enum class FeedResult { NoInput, Fed, EndOfStream, Fatal };

FeedResult feedInput(Track &track, bool &inputEos) {
    if (inputEos) return FeedResult::NoInput;

    const ssize_t index = A.codecDequeueInput(track.codec, 0);
    // FIX: only "try again later" is harmless. Other negatives are codec errors.
    if (index == AMEDIACODEC_INFO_TRY_AGAIN_LATER) return FeedResult::NoInput;
    if (index < 0) return FeedResult::Fatal;
    const size_t slot = static_cast<size_t>(index);

    size_t capacity = 0;
    uint8_t *buffer = A.codecGetInput(track.codec, slot, &capacity);
    if (!buffer) {
        // Return the dequeued slot instead of leaking it indefinitely.
        A.codecQueueInput(track.codec, slot, 0, 0, 0, 0);
        return FeedResult::Fatal;
    }

    const ssize_t sampleSize = A.extractorReadSampleData(track.extractor, buffer, capacity);
    if (sampleSize < 0) {
        // FIX: if a sample is still waiting, the read failed (for example the
        // buffer is too small). That is not the end of the file.
        if (A.extractorGetSampleTime(track.extractor) >= 0) {
            A.codecQueueInput(track.codec, slot, 0, 0, 0, 0);
            return FeedResult::Fatal;
        }
        const media_status_t result = A.codecQueueInput(
            track.codec, slot, 0, 0, 0, AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
        if (result != AMEDIA_OK) return FeedResult::Fatal;
        inputEos = true;
        return FeedResult::EndOfStream;
    }
    if (static_cast<size_t>(sampleSize) > capacity) {
        A.codecQueueInput(track.codec, slot, 0, 0, 0, 0);
        return FeedResult::Fatal;
    }

    int64_t pts = A.extractorGetSampleTime(track.extractor);
    if (pts < 0) pts = 0;
    const media_status_t queued = A.codecQueueInput(
        track.codec, slot, 0, static_cast<size_t>(sampleSize),
        static_cast<uint64_t>(pts), 0);
    if (queued != AMEDIA_OK) return FeedResult::Fatal;

    A.extractorAdvance(track.extractor);
    return FeedResult::Fed;
}
ack.extractor) >= 0) {
            A.codecQueueInput(track.codec, slot, 0, 0, 0, 0);
            return FeedResult::Fatal;
        }
        const media_status_t result = A.codecQueueInput(
            track.codec, slot, 0, 0, 0, AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
        if (result != AMEDIA_OK) return FeedResult::Fatal;
        inputEos = true;
        return FeedResult::EndOfStream;
    }
    if (static_cast<size_t>(sampleSize) > capacity) {
        A.codecQueueInput(track.codec, slot, 0, 0, 0, 0);
        return FeedResult::Fatal;
    }

    int64_t pts = A.extractorGetSampleTime(track.extractor);
    if (pts < 0) pts = 0;
    const media_status_t queued = A.codecQueueInput(
        track.codec, slot, 0, static_cast<size_t>(sampleSize),
        static_cast<uint64_t>(pts), 0);
    if (queued != AMEDIA_OK) return FeedResult::Fatal;

    A.extractorAdvance(track.extractor);
    return FeedResult::Fed;
}
