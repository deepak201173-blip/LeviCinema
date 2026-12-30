#include <pl/ModMenu.hpp>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <dlfcn.h>
#include <filesystem>
#include <mutex>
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

std::atomic<bool> gPlaying{false};
std::atomic<bool> gVisible{true};
std::atomic<bool> gStarted{false};
std::atomic<int64_t> gBasePosUs{0};
std::atomic<int64_t> gBaseTimeMs{0};
std::atomic<int64_t> gDurationUs{0};
std::atomic<int64_t> gSeekTargetUs{0};
std::atomic<int> gSeekGen{0};
std::mutex gClockMutex;

int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

int64_t positionUs() {
    int64_t pos = gBasePosUs.load();
    if (gPlaying.load()) pos += (nowMs() - gBaseTimeMs.load()) * 1000;
    return std::max<int64_t>(0, pos);
}

void submitScreen() {
    if (!gVisible.load()) {
        std::vector<pl::modmenu::DrawCommand> empty;
        pl::modmenu::submitDrawCommands(kModuleId, empty);
        return;
    }
    pl::modmenu::DrawCommand cmd{};
    cmd.type = pl::modmenu::DrawCommandType::Image;
    cmd.x = 20.0f;
    cmd.y = 20.0f;
    cmd.w = 320.0f;
    cmd.h = 180.0f;
    cmd.imageId = kImageId;
    cmd.color = 0xFFFFFFFF;
    const pl::modmenu::DrawCommand cmds[] = {cmd};
    pl::modmenu::submitDrawCommands(kModuleId, cmds);
}

void setPlaying(bool play) {
    std::lock_guard<std::mutex> lock(gClockMutex);
    if (play) {
        gVisible.store(true);
        if (!gPlaying.load()) {
            gBaseTimeMs.store(nowMs());
            gPlaying.store(true);
        }
        submitScreen();
    } else {
        if (gPlaying.load()) {
            gBasePosUs.store(positionUs());
            gPlaying.store(false);
        }
    }
}

void turnOff() {
    setPlaying(false);
    gVisible.store(false);
    submitScreen();
}

void seekBy(int64_t seconds) {
    int64_t target = positionUs() + seconds * 1000000;
    target = std::max<int64_t>(0, target);
    int64_t dur = gDurationUs.load();
    if (dur > 0) {
        target = std::min(target, std::max<int64_t>(0, dur - 1000000));
    }
    {
        std::lock_guard<std::mutex> lock(gClockMutex);
        gBasePosUs.store(target);
        gBaseTimeMs.store(nowMs());
        gVisible.store(true);
        gPlaying.store(true);
    }
    gSeekTargetUs.store(target);
    gSeekGen.fetch_add(1);
    submitScreen();
}

void onButton(std::string_view buttonId, pl::modmenu::ButtonEvent event, float value) {
    (void)event;
    (void)value;
    static std::mutex mutex;
    static std::unordered_map<std::string, int64_t> lastTap;
    std::string id(buttonId);
    {
        std::lock_guard<std::mutex> lock(mutex);
        int64_t now = nowMs();
        if (now - lastTap[id] < 350) return;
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
    decltype(&AAudioStream_setBufferSizeInFrames) audioSetBufferSize = nullptr;
    decltype(&AAudioStream_close) audioClose = nullptr;
};

Api A;
bool gApiOk = false;

bool loadApi() {
    static std::once_flag once;
    std::call_once(once, [] {
        void *media = dlopen("libmediandk.so", RTLD_NOW);
        void *audio = dlopen("libaaudio.so", RTLD_NOW);
        if (!media || !audio) return;
#define LOAD(field, lib, name) \
    A.field = reinterpret_cast<decltype(A.field)>(dlsym(lib, name))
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
        LOAD(audioSetBufferSize, audio, "AAudioStream_setBufferSizeInFrames");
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
