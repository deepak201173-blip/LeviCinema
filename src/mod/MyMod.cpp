#include <pl/ModMenu.hpp>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <dlfcn.h>
#include <filesystem>
#include <mutex>
#include <limits>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#include "mod/MyMod.h"
#include <pl/Mod.hpp>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaExtractor.h>
#include <media/NdkMediaFormat.h>
#include <aaudio/AAudio.h>

namespace clange_me {
namespace {

constexpr const char *kModuleId = "levicinema.screen";
constexpr const char *kImageId = "levicinema.movie";
constexpr int kScreenW = 320;
constexpr int kScreenH = 180;
constexpr int kYuv420Planar = 19;
constexpr int kYuv420SemiPlanar = 21;
constexpr int64_t kDecodeTimeoutUs = 10000;
constexpr int64_t kVideoEarlyUs = 20000;
constexpr int64_t kAudioEarlyUs = 10000;

// Put the movie at one of these locations. The first readable file wins.
constexpr const char *kMoviePaths[] = {
    "/storage/emulated/0/Download/movie.mp4",
    "/sdcard/Download/movie.mp4",
    "/storage/emulated/0/Movies/movie.mp4",
};

std::atomic<bool> gPlaying{false};
std::atomic<bool> gVisible{true};
std::atomic<bool> gStopWorkers{false};
std::atomic<bool> gWorkersRunning{false};
std::atomic<int> gWorkersExited{0};
std::atomic<bool> gAtEnd{false};
std::atomic<bool> gVideoEos{false};
std::atomic<bool> gAudioEos{false};
std::atomic<bool> gAudioInitialized{false};
std::atomic<bool> gAudioAvailable{false};
std::atomic<int64_t> gBasePosUs{0};
std::atomic<int64_t> gBaseTimeMs{0};
std::atomic<int64_t> gDurationUs{0};
std::atomic<int64_t> gSeekTargetUs{0};
std::atomic<uint64_t> gSeekGen{0};
std::mutex gClockMutex;
std::mutex gWorkerMutex;
std::thread gVideoThread;
std::thread gAudioThread;

int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

int64_t positionUs() {
    int64_t pos = gBasePosUs.load(std::memory_order_relaxed);
    if (gPlaying.load(std::memory_order_relaxed)) {
        pos += (nowMs() - gBaseTimeMs.load(std::memory_order_relaxed)) * 1000;
    }
    return std::max<int64_t>(0, pos);
}

void ensureWorkers();
void maybeFinishPlayback();
void setPlaying(bool play);

void workerExited() {
    if (gWorkersExited.fetch_add(1, std::memory_order_acq_rel) + 1 >= 2) {
        gWorkersRunning.store(false, std::memory_order_release);
    }
}

struct WorkerExitGuard {
    ~WorkerExitGuard() { workerExited(); }
};

void abortPlayback() {
    gStopWorkers.store(true, std::memory_order_release);
    setPlaying(false);
}

void submitScreen() {
    if (!gVisible.load(std::memory_order_relaxed)) {
        std::vector<pl::modmenu::DrawCommand> empty;
        pl::modmenu::submitDrawCommands(kModuleId, empty);
        return;
    }

    pl::modmenu::DrawCommand cmd{};
    cmd.type = pl::modmenu::DrawCommandType::Image;
    cmd.x = 20.0f;
    cmd.y = 20.0f;
    cmd.w = static_cast<float>(kScreenW);
    cmd.h = static_cast<float>(kScreenH);
    cmd.imageId = kImageId;
    cmd.color = 0xFFFFFFFF;
    const pl::modmenu::DrawCommand cmds[] = {cmd};
    pl::modmenu::submitDrawCommands(kModuleId, cmds);
}

void setPlaying(bool play) {
    if (play) ensureWorkers();

    std::lock_guard<std::mutex> lock(gClockMutex);
    if (play) {
        gVisible.store(true, std::memory_order_relaxed);
        if (gAtEnd.exchange(false, std::memory_order_relaxed)) {
            // Pressing Play after EOS starts the movie again from the beginning.
            gBasePosUs.store(0, std::memory_order_relaxed);
            gSeekTargetUs.store(0, std::memory_order_relaxed);
            gSeekGen.fetch_add(1, std::memory_order_release);
            gVideoEos.store(false, std::memory_order_relaxed);
            gAudioEos.store(false, std::memory_order_relaxed);
        }
        if (!gPlaying.load(std::memory_order_relaxed)) {
            gBaseTimeMs.store(nowMs(), std::memory_order_relaxed);
            gPlaying.store(true, std::memory_order_relaxed);
        }
        submitScreen();
    } else if (gPlaying.load(std::memory_order_relaxed)) {
        gBasePosUs.store(positionUs(), std::memory_order_relaxed);
        gPlaying.store(false, std::memory_order_relaxed);
    }
}

void turnOff() {
    setPlaying(false);
    gVisible.store(false, std::memory_order_relaxed);
    submitScreen();
}

void seekBy(int64_t seconds) {
    ensureWorkers();
    const bool wasPlaying = gPlaying.load(std::memory_order_relaxed);
    int64_t target = positionUs() + seconds * 1000000;
    target = std::max<int64_t>(0, target);
    const int64_t duration = gDurationUs.load(std::memory_order_relaxed);
    if (duration > 0) target = std::min(target, duration);

    {
        std::lock_guard<std::mutex> lock(gClockMutex);
        gBasePosUs.store(target, std::memory_order_relaxed);
        gBaseTimeMs.store(nowMs(), std::memory_order_relaxed);
        gPlaying.store(wasPlaying, std::memory_order_relaxed);
        gVisible.store(true, std::memory_order_relaxed);
        gAtEnd.store(false, std::memory_order_relaxed);
    }

    // Publish the seek target before changing the generation. Worker threads
    // use the generation as the notification that the target is ready.
    gSeekTargetUs.store(target, std::memory_order_relaxed);
    gVideoEos.store(false, std::memory_order_relaxed);
    gAudioEos.store(false, std::memory_order_relaxed);
    gSeekGen.fetch_add(1, std::memory_order_release);
    submitScreen();
}

void onButton(std::string_view buttonId, pl::modmenu::ButtonEvent event, float value) {
    (void)event;
    (void)value;
    static std::mutex debounceMutex;
    static std::unordered_map<std::string, int64_t> lastTap;

    const std::string id(buttonId);
    {
        std::lock_guard<std::mutex> lock(debounceMutex);
        const int64_t now = nowMs();
        const auto it = lastTap.find(id);
        if (it != lastTap.end() && now - it->second < 350) return;
        lastTap[id] = now;
    }

    if (id == "levicinema.play") setPlaying(true);
    else if (id == "levicinema.pause") setPlaying(false);
    else if (id == "levicinema.off") turnOff();
    else if (id == "levicinema.rewind") seekBy(-10);
    else if (id == "levicinema.forward") seekBy(10);
}

void onModuleToggle(std::string_view moduleId, bool enabled) {
    (void)moduleId;
    if (enabled) setPlaying(true);
    else turnOff();
}

struct Api {
    decltype(&AMediaExtractor_new) extractorNew = nullptr;
    decltype(&AMediaExtractor_delete) extractorDelete = nullptr;
    decltype(&AMediaExtractor_setDataSource) extractorSetDataSource = nullptr;
    decltype(&AMediaExtractor_getTrackCount) extractorGetTrackCount = nullptr;
    decltype(&AMediaExtractor_getTrackFormat) extractorGetTrackFormat = nullptr;
    decltype(&AMediaExtractor_selectTrack) extractorSelectTrack = nullptr;
    decltype(&AMediaExtractor_readSampleData) extractorReadSampleData = nullptr;
    decltype(&AMediaExtractor_getSampleTime) extractorGetSampleTime = nullptr;
    decltype(&AMediaExtractor_advance) extractorAdvance = nullptr;
    decltype(&AMediaExtractor_seekTo) extractorSeekTo = nullptr;

    decltype(&AMediaFormat_delete) formatDelete = nullptr;
    decltype(&AMediaFormat_getString) formatGetString = nullptr;
    decltype(&AMediaFormat_getInt32) formatGetInt32 = nullptr;
    decltype(&AMediaFormat_getInt64) formatGetInt64 = nullptr;
    decltype(&AMediaFormat_setInt32) formatSetInt32 = nullptr;

    decltype(&AMediaCodec_createDecoderByType) codecCreate = nullptr;
    decltype(&AMediaCodec_configure) codecConfigure = nullptr;
    decltype(&AMediaCodec_start) codecStart = nullptr;
    decltype(&AMediaCodec_stop) codecStop = nullptr;
    decltype(&AMediaCodec_delete) codecDelete = nullptr;
    decltype(&AMediaCodec_flush) codecFlush = nullptr;
    decltype(&AMediaCodec_dequeueInputBuffer) codecDequeueInput = nullptr;
    decltype(&AMediaCodec_getInputBuffer) codecGetInput = nullptr;
    decltype(&AMediaCodec_queueInputBuffer) codecQueueInput = nullptr;
    decltype(&AMediaCodec_dequeueOutputBuffer) codecDequeueOutput = nullptr;
    decltype(&AMediaCodec_getOutputBuffer) codecGetOutput = nullptr;
    decltype(&AMediaCodec_releaseOutputBuffer) codecReleaseOutput = nullptr;
    decltype(&AMediaCodec_getOutputFormat) codecGetOutputFormat = nullptr;

    decltype(&AAudio_createStreamBuilder) audioCreateBuilder = nullptr;
    decltype(&AAudioStreamBuilder_setDirection) audioSetDirection = nullptr;
    decltype(&AAudioStreamBuilder_setFormat) audioSetFormat = nullptr;
    decltype(&AAudioStreamBuilder_setChannelCount) audioSetChannels = nullptr;
    decltype(&AAudioStreamBuilder_setSampleRate) audioSetRate = nullptr;
    decltype(&AAudioStreamBuilder_setUsage) audioSetUsage = nullptr;
    decltype(&AAudioStreamBuilder_setContentType) audioSetContent = nullptr;
    decltype(&AAudioStreamBuilder_setBufferCapacityInFrames) audioSetCapacity = nullptr;
    decltype(&AAudioStreamBuilder_openStream) audioOpen = nullptr;
    decltype(&AAudioStreamBuilder_delete) audioDeleteBuilder = nullptr;
    decltype(&AAudioStream_requestStart) audioStart = nullptr;
    decltype(&AAudioStream_requestPause) audioPause = nullptr;
    decltype(&AAudioStream_requestFlush) audioFlush = nullptr;
    decltype(&AAudioStream_write) audioWrite = nullptr;
    // Use explicit ABI-compatible pointer types so this still compiles with
    // older NDK headers that do not declare the API-26 frame-counter helpers.
    int64_t (*audioGetFramesRead)(AAudioStream *) = nullptr;
    int64_t (*audioGetFramesWritten)(AAudioStream *) = nullptr;
    decltype(&AAudioStream_setBufferSizeInFrames) audioSetBufferSize = nullptr;
    decltype(&AAudioStream_close) audioClose = nullptr;
};

Api A;
bool gMediaApiOk = false;
bool gAudioApiOk = false;

bool loadApi() {
    static std::once_flag once;
    std::call_once(once, [] {
        // Keep these handles alive for as long as the function pointers are used.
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
            A.formatGetInt64 && A.formatSetInt32 && A.codecCreate && A.codecConfigure &&
            A.codecStart && A.codecStop && A.codecDelete && A.codecFlush &&
            A.codecDequeueInput && A.codecGetInput && A.codecQueueInput &&
            A.codecDequeueOutput && A.codecGetOutput && A.codecReleaseOutput &&
            A.codecGetOutputFormat;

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

        // Audio is optional: a missing AAudio symbol must not disable video.
        gAudioApiOk = A.audioCreateBuilder && A.audioSetDirection &&
                      A.audioSetFormat && A.audioSetChannels && A.audioSetRate &&
                      A.audioSetUsage && A.audioSetContent && A.audioSetCapacity &&
                      A.audioOpen && A.audioDeleteBuilder && A.audioStart &&
                      A.audioPause && A.audioFlush && A.audioWrite && A.audioClose;
#undef LOAD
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
    if (index < 0) return FeedResult::NoInput;

    size_t capacity = 0;
    uint8_t *buffer = A.codecGetInput(track.codec, static_cast<size_t>(index), &capacity);
    if (!buffer) {
        // Return the dequeued slot instead of leaking it indefinitely.
        A.codecQueueInput(track.codec, static_cast<size_t>(index), 0, 0, 0, 0);
        return FeedResult::Fatal;
    }

    const ssize_t sampleSize = A.extractorReadSampleData(track.extractor, buffer, capacity);
    if (sampleSize < 0) {
        const media_status_t result = A.codecQueueInput(
            track.codec, static_cast<size_t>(index), 0, 0, 0,
            AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
        if (result != AMEDIA_OK) return FeedResult::Fatal;
        inputEos = true;
        return FeedResult::EndOfStream;
    }
    if (static_cast<size_t>(sampleSize) > capacity) {
        A.codecQueueInput(track.codec, static_cast<size_t>(index), 0, 0, 0, 0);
        return FeedResult::Fatal;
    }

    int64_t pts = A.extractorGetSampleTime(track.extractor);
    if (pts < 0) pts = 0;
    const media_status_t queued = A.codecQueueInput(
        track.codec, static_cast<size_t>(index), 0,
        static_cast<size_t>(sampleSize), static_cast<uint64_t>(pts), 0);
    if (queued != AMEDIA_OK) return FeedResult::Fatal;

    A.extractorAdvance(track.extractor);
    return FeedResult::Fed;
}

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
            A.formatGetInt64 && A.formatSetInt32 && A.codecCreate && A.codecConfigure &&
            A.codecStart && A.codecStop && A.codecDelete && A.codecFlush &&
            A.codecDequeueInput && A.codecGetInput && A.codecQueueInput &&
            A.codecDequeueOutput && A.codecGetOutput && A.codecReleaseOutput &&
            A.codecGetOutputFormat;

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

        // Audio is optional: a missing AAudio symbol must not disable video.
        gAudioApiOk = A.audioCreateBuilder && A.audioSetDirection &&
                      A.audioSetFormat && A.audioSetChannels && A.audioSetRate &&
                      A.audioSetUsage && A.audioSetContent && A.audioSetCapacity &&
                      A.audioOpen && A.audioDeleteBuilder && A.audioStart &&
                      A.audioPause && A.audioFlush && A.audioWrite && A.audioClose;
#undef LOAD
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
    if (index < 0) return FeedResult::NoInput;

    size_t capacity = 0;
    uint8_t *buffer = A.codecGetInput(track.codec, static_cast<size_t>(index), &capacity);
    if (!buffer) {
        // Return the dequeued slot instead of leaking it indefinitely.
        A.codecQueueInput(track.codec, static_cast<size_t>(index), 0, 0, 0, 0);
        return FeedResult::Fatal;
    }

    const ssize_t sampleSize = A.extractorReadSampleData(track.extractor, buffer, capacity);
    if (sampleSize < 0) {
        const media_status_t result = A.codecQueueInput(
            track.codec, static_cast<size_t>(index), 0, 0, 0,
            AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
        if (result != AMEDIA_OK) return FeedResult::Fatal;
        inputEos = true;
        return FeedResult::EndOfStream;
    }
    if (static_cast<size_t>(sampleSize) > capacity) {
        A.codecQueueInput(track.codec, static_cast<size_t>(index), 0, 0, 0, 0);
        return FeedResult::Fatal;
    }

    int64_t pts = A.extractorGetSampleTime(track.extractor);
    if (pts < 0) pts = 0;
    const media_status_t queued = A.codecQueueInput(
        track.codec, static_cast<size_t>(index), 0,
        static_cast<size_t>(sampleSize), static_cast<uint64_t>(pts), 0);
    if (queued != AMEDIA_OK) return FeedResult::Fatal;

    A.extractorAdvance(track.extractor);
    return FeedResult::Fed;
}

tream_setBufferSizeInFrames");
        LOAD(audioClose, audio, "AAudioStream_close");
#undef LOAD
        gApiOk = A.extractorNew && A.extractorSetDataSource && A.codecCreate &&
                 A.codecConfigure && A.codecStart && A.codecDequeueInput &&
                 A.codecDequeueOutput && A.audioCreateBuilder && A.audioOpen &&
                 A.audioWrite;
    });
    return gApiOk;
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
};

bool openTrack(const char *kind, Track &track) {
    const char *paths[] = {"/storage/emulated/0/Download/movie.mp4",
                           "/sdcard/Download/movie.mp4",
                           "/storage/emulated/0/Movies/movie.mp4"};
    for (const char *path : paths) {
        AMediaExtractor *extractor = A.extractorNew();
        if (!extractor) continue;
        if (A.extractorSetDataSource(extractor, path) != 0) {
            A.extractorDelete(extractor);
            continue;
        }
        size_t count = A.extractorGetTrackCount(extractor);
        for (size_t i = 0; i < count; ++i) {
            AMediaFormat *format = A.extractorGetTrackFormat(extractor, i);
            if (!format) continue;
            const char *mime = nullptr;
            A.formatGetString(format, "mime", &mime);
            if (mime && std::strncmp(mime, kind, std::strlen(kind)) == 0) {
                track.extractor = extractor;
                track.format = format;
                track.mime = mime;
                A.extractorSelectTrack(extractor, i);
                A.formatGetInt32(format, "width", &track.width);
                A.formatGetInt32(format, "height", &track.height);
                A.formatGetInt32(format, "sample-rate", &track.sampleRate);
                A.formatGetInt32(format, "channel-count", &track.channels);
                int64_t duration = 0;
                if (A.formatGetInt64(format, "durationUs", &duration) && duration > 0)
                    gDurationUs.store(duration);
                return true;
            }
            A.formatDelete(format);
        }
        A.extractorDelete(extractor);
    }
    return false;
}

bool startCodec(Track &track, bool video) {
    if (video) A.formatSetInt32(track.format, "color-format", 2130706688);
    track.codec = A.codecCreate(track.mime.c_str());
    if (!track.codec) return false;
    if (A.codecConfigure(track.codec, track.format, nullptr, nullptr, 0) != 0) return false;
    return A.codecStart(track.codec) == 0;
}

bool feedInput(Track &track, bool &inputEos) {
    if (inputEos) return false;
    ssize_t index = A.codecDequeueInput(track.codec, 0);
    if (index < 0) return false;
    size_t capacity = 0;
    uint8_t *buffer = A.codecGetInput(track.codec, static_cast<size_t>(index), &capacity);
    if (!buffer) return false;
    ssize_t size = A.extractorReadSampleData(track.extractor, buffer, capacity);
    if (size < 0) {
        A.codecQueueInput(track.codec, static_cast<size_t>(index
