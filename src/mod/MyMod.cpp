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
            applyDefaultGroupConfig(config_.default_group);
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
        permission::PermissionManager::getInstance().reloadCache(next.enable_cache_warmup);
        applyDefaultGroupConfig(next.default_group);
        m_cleanupScheduler->setInterval(next.cleanup_interval_seconds);
        config_.cleanup_interval_seconds = next.cleanup_interval_seconds;
        config_.enable_cache_warmup = next.enable_cache_warmup;
        config_.default_group = next.default_group;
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

void MyMod::applyDefaultGroupConfig(const std::string& defaultGroup) {
    auto& pm = permission::PermissionManager::getInstance();
    if (!defaultGroup.empty()) {
        if (!pm.groupExists(defaultGroup) && !pm.createGroup(defaultGroup, "默认权限组")) {
            getSelf().getLogger().warn("创建默认权限组 '{}' 失败。", defaultGroup);
        }
        if (!pm.setDefaultGroup(defaultGroup)) {
            getSelf().getLogger().warn("设置默认权限组 '{}' 失败。", defaultGroup);
        }
    } else {
        pm.setDefaultGroup("");
    }
}

bool MyMod::setDefaultGroupConfig(const std::string& groupName) {
    if (!permission::PermissionManager::getInstance().setDefaultGroup(groupName)) {
        return false;
    }
    config_.default_group = groupName;
    auto configPath       = getSelf().getConfigDir();
    configPath           /= "config.json";
    configPath.make_preferred();
    if (!ll::config::saveConfig(config_, configPath)) {
        getSelf().getLogger().warn("保存默认权限组配置到 config.json 失败。");
    }
    return true;
}

} // namespace BA

LL_REGISTER_MOD(BA::MyMod, BA::MyMod::getInstance());
