#include <pl/ModMenu.hpp>
#include <chrono>
#include <thread>
#include <vector>
#include "mod/MyMod.h"

#include <filesystem>

#include <pl/Mod.hpp>

namespace clange_me {

ClangeMeMod &ClangeMeMod::instance() {
    static ClangeMeMod instance;
    return instance;
}

ClangeMeMod::ClangeMeMod() : mSelf(*ll::mod::NativeMod::current()) {}

bool ClangeMeMod::load() {
    auto &self = getSelf();
    self.getLogger().debug("Loading...");

    std::error_code ec;
    std::filesystem::create_directories(self.getDataDir(), ec);
    if (ec) {
        self.getLogger().error("Failed to create data directory {}: {}", self.getDataDir().string(),
                               ec.message());
        return false;
    }

    std::filesystem::create_directories(self.getConfigDir(), ec);
    if (ec) {
        self.getLogger().error("Failed to create config directory {}: {}",
                               self.getConfigDir().string(), ec.message());
        return false;
    }

    mConfigFile.emplace();
    if (!mConfigFile->load()) {
        self.getLogger().warn("Failed to load typed config");
        return false;
    }
    mConfig = mConfigFile->value();

    self.getLogger().info("Loaded {} from {}", self.getName(), self.getModDir().string());
    return true;
}

bool ClangeMeMod::enable() {
    auto &self = getSelf();
    self.getLogger().debug("Enabling...");
    if (!mConfig.enabled) {
        self.getLogger().info("clange_me is disabled by config");
        return true;
    }
    constexpr const char *ModuleId = "levicinema.screen";
    std::vector<unsigned char> px(320 * 180 * 4);
    for (int y = 0; y < 180; ++y) {
        for (int x = 0; x < 320; ++x) {
            auto i = (y * 320 + x) * 4;
            px[i] = static_cast<unsigned char>(x * 255 / 319);
            px[i + 1] = static_cast<unsigned char>(y * 255 / 179);
            px[i + 2] = 128;
            px[i + 3] = 255;
        }
    }
    bool imgOk = pl::modmenu::registerImage("levicinema.test", px, 320, 180);
    bool modOk = pl::modmenu::ModuleBuilder(ModuleId, "Levi Cinema")
                     .modId(self.getId())
    .defaultEnabled(true)
                     .registerModule();pl::modmenu::registerImage("levicinema.test", px, 320, 180);
    pl::modmenu::DrawCommand cmd{};
    cmd.type = pl::modmenu::DrawCommandType::Image;
    cmd.x = 20.0f;
    cmd.y = 20.0f;
    cmd.w = 320.0f;
    cmd.h = 180.0f;
    cmd.imageId = "levicinema.test";cmd.color = 0xFFFFFFFF;
    auto submit = [ModuleId, cmd, px] {
            const pl::modmenu::DrawCommand cmds[] = {cmd};
    pl::modmenu::submitDrawCommands(ModuleId, cmds);
    };
    submit();
    std::thread([submit] { while (true){

        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        submit();
    } }).detach();
    self.getLogger().info("LeviCinema test: image={} module={}", imgOk, modOk);
    return true;
    self.getLogger().info("Config message: {}", mConfig.message);
    return true;
}

bool ClangeMeMod::disable() {
    getSelf().getLogger().debug("Disabling...");
    // Undo enable-time state here.
    return true;
}

bool ClangeMeMod::unload() {
    getSelf().getLogger().debug("Unloading...");
    // Release load-time resources here.
    mConfigFile.reset();
    return true;
}

} // namespace clange_me
