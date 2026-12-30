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
    if (dur
