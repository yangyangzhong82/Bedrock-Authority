#include "mod/MyMod.h"
#include "mod/ScriptApi.h"

#include "command/Command.h"
#include "db/DatabaseFactory.h"
#include "http/HttpServer.h"
#include "ll/api/Config.h"
#include "ll/api/mod/RegisterHelper.h"
#include "permission/PermissionManager.h" // 添加 PermissionManager 头文件
#include <exception>
namespace BA {

namespace {
bool validDefaultGroupMode(const std::string& mode) {
    return mode == "fallback" || mode == "always";
}
} // namespace

MyMod& MyMod::getInstance() {
    static MyMod instance;
    return instance;
}

bool MyMod::load() {
    getSelf().getLogger().debug("Loading mod...");
    // load config
    auto configPath  = getSelf().getConfigDir();
    configPath      /= "config.json";
    configPath.make_preferred();
    // initialize default config
    bool noRewrite = ll::config::loadConfig(config_, configPath);
    if (!validDefaultGroupMode(config_.default_group_mode)) {
        getSelf().getLogger().error("default_group_mode 仅支持 fallback 或 always。");
        return false;
    }
    getSelf().getLogger().info(
        "Config loaded: type={}, version={} (rewrite: {})",
        config_.db_type,
        config_.version,
        noRewrite ? "false" : "true"
    );
    // create database
    try {
        if (config_.db_type == "sqlite") {
            db_ = db::DatabaseFactory::createSQLite(config_.sqlite_path);
        } else if (config_.db_type == "mysql") {
            db_ = db::DatabaseFactory::createMySQL(
                config_.mysql_host,
                config_.mysql_user,
                config_.mysql_password,
                config_.mysql_db,
                config_.mysql_port
            );
        } else if (config_.db_type == "postgresql") {
            db_ = db::DatabaseFactory::createPostgreSQL(
                config_.postgresql_host,
                config_.postgresql_user,
                config_.postgresql_password,
                config_.postgresql_db,
                config_.postgresql_port
            );
        }

        getSelf().getLogger().info("Database '{}' initialized", config_.db_type);

        // 初始化 PermissionManager
        if (db_) {
            if (!permission::PermissionManager::getInstance().init(
                    db_.get(),
                    config_.enable_cache_warmup,
                    config_.cache_worker_threads
                )) { // 使用 get() 获取原始指针并传递预热配置和线程池大小
                getSelf().getLogger().error("PermissionManager 初始化失败，无法继续加载。");
                return false; // 阻止加载
            }
            if (!applyDefaultGroupConfig(config_)) return false;
            getSelf().getLogger().info("PermissionManager initialized with the database connection.");

            // 初始化 HttpServer
            httpServer_ =
                std::make_unique<http::HttpServer>(getSelf(), config_, permission::PermissionManager::getInstance());

            // 初始化 CleanupScheduler
            m_cleanupScheduler = std::make_unique<permission::CleanupScheduler>(config_.cleanup_interval_seconds);
            getSelf().getLogger().info("CleanupScheduler initialized with interval {} seconds.", config_.cleanup_interval_seconds);

        } else {
            // 这个分支理论上不应该执行，因为如果 db_ 为空，上面的 catch 会捕获异常
            getSelf().getLogger().error(
                "Database pointer is null after creation attempt, cannot initialize PermissionManager."
            );            // 使用 error 级别
            return false; // 阻止加载
        }

    } catch (const std::exception& e) {
        getSelf().getLogger().error("Error initializing database '{}': {}", config_.db_type, e.what());
        return false;
    }
    getSelf().getLogger().info("Load sequence complete");
    // Code for loading the mod goes here.
    return true;
}

bool MyMod::reload() {
    std::lock_guard lock(defaultConfigMutex_);
    try {
        const auto content = ll::file_utils::readFile(getSelf().getConfigDir() / "config.json");
        if (!content) return false;
        config::Config next;
        auto data = ll::config::ParseType<nlohmann::ordered_json>{}(*content);
        ll::reflection::deserialize(next, data).value();
        if (next.cleanup_interval_seconds <= 0) {
            getSelf().getLogger().error("cleanup_interval_seconds 必须大于零。");
            return false;
        }
        if (!validDefaultGroupMode(next.default_group_mode)) {
            getSelf().getLogger().error("default_group_mode 仅支持 fallback 或 always。");
            return false;
        }
        auto& pm = permission::PermissionManager::getInstance();
        pm.reloadCache(next.enable_cache_warmup);
        if (!applyDefaultGroupConfig(next)) return false;
        config_.default_group_mode = next.default_group_mode;
        m_cleanupScheduler->setInterval(next.cleanup_interval_seconds);
        config_.cleanup_interval_seconds = next.cleanup_interval_seconds;
        config_.enable_cache_warmup = next.enable_cache_warmup;
        config_.default_group = pm.getDefaultGroup();
        config_.http_server_token = next.http_server_token;
        if (httpServer_) {
            httpServer_->updateToken(config_.http_server_token);
        }
        return true;
    } catch (const std::exception& e) {
        getSelf().getLogger().error("重载权限配置失败：{}", e.what());
        return false;
    }
}

bool MyMod::enable() {
    getSelf().getLogger().info("Enabling mod...");
    // Code for enabling the mod goes here.
    if (httpServer_) {
        httpServer_->start();
    }
    if (m_cleanupScheduler) {
        m_cleanupScheduler->start();
    }
    getSelf().getLogger().info("Mod enabled");
    BA::Command::RegisterCommands();
    BA::registerScriptApi();

    return true;
}

bool MyMod::disable() {
    getSelf().getLogger().info("Disabling mod...");

    // 停止 HTTP 服务器
    if (httpServer_) {
        httpServer_->stop();
    }

    // 停止清理调度器
    if (m_cleanupScheduler) {
        m_cleanupScheduler->stop();
    }
    // 关闭 PermissionManager，停止其异步工作线程
    permission::PermissionManager::getInstance().shutdown();
    getSelf().getLogger().info("Mod disabled");
    return true;
}

bool MyMod::applyDefaultGroupConfig(const config::Config& config) {
    auto& pm = permission::PermissionManager::getInstance();
    auto& name = config.default_group;
    if (!name.empty() && !pm.groupExists(name) && !pm.createGroup(name, "默认权限组")) {
        getSelf().getLogger().error("创建默认组 '{}' 失败，{}", name, pm.lastResultMessage());
        return false;
    }
    return pm.configureDefaultGroup(name, config.default_group_mode == "always");
}

bool MyMod::setDefaultGroupConfig(const std::string& groupName, const std::string& mode) {
    std::lock_guard lock(defaultConfigMutex_);
    auto& pm = permission::PermissionManager::getInstance();
    auto next = config_;
    if (!mode.empty()) next.default_group_mode = mode;
    if (!validDefaultGroupMode(next.default_group_mode)) return false;
    auto oldGroup = pm.getDefaultGroup();
    auto oldMode = pm.alwaysApplyDefaultGroup();
    if (!pm.configureDefaultGroup(groupName, next.default_group_mode == "always")) return false;
    next.default_group = pm.getDefaultGroup();
    if (!ll::config::saveConfig(next, getSelf().getConfigDir() / "config.json")) {
        pm.configureDefaultGroup(oldGroup, oldMode);
        getSelf().getLogger().error("保存默认权限组配置失败。");
        return false;
    }
    config_.default_group = next.default_group;
    config_.default_group_mode = next.default_group_mode;
    return true;
}

} // namespace BA

LL_REGISTER_MOD(BA::MyMod, BA::MyMod::getInstance());
