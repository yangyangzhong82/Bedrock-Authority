#pragma once

#include "ll/api/mod/NativeMod.h"
#include <memory>
#include "config/Config.h"
#include "db/IDatabase.h"
#include "http/HttpServer.h"

#include "permission/CleanupScheduler.h" // 包含 CleanupScheduler 头文件

namespace BA {

class MyMod {

public:
    static MyMod& getInstance();

    MyMod() : mSelf(*ll::mod::NativeMod::current()) {}

    [[nodiscard]] ll::mod::NativeMod& getSelf() const { return mSelf; }

    /// @return True if the mod is loaded successfully.
    bool load();

    /// @return True if the mod is enabled successfully.
    bool enable();
    bool reload();

    /// @return True if the mod is disabled successfully.
    bool disable();

    bool setDefaultGroupConfig(const std::string& groupName, const std::string& mode = "");

    // TODO: Implement this method if you need to unload the mod.
    // /// @return True if the mod is unloaded successfully.
    // bool unload();

private:
    bool applyDefaultGroupConfig(const config::Config& config);
    std::recursive_mutex defaultConfigMutex_;

    ll::mod::NativeMod& mSelf;
    BA::config::Config config_;
    std::unique_ptr<db::IDatabase> db_;
    std::unique_ptr<http::HttpServer> httpServer_;
    std::unique_ptr<permission::CleanupScheduler> m_cleanupScheduler; // Add CleanupScheduler member
};

} // namespace BA
