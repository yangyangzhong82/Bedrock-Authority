#pragma once

#include <string>

namespace BA {
namespace config {

struct Config {
    int          version     = 2;
    std::string  db_type     = "sqlite";
    std::string  sqlite_path = "ba.db";
    std::string  mysql_host  = "127.0.0.1";
    std::string  mysql_user  = "root";
    std::string  mysql_password;
    std::string  mysql_db        = "ba";
    unsigned int mysql_port      = 3306;
    std::string  postgresql_host = "127.0.0.1";
    std::string  postgresql_user = "postgres";
    std::string  postgresql_password;
    std::string  postgresql_db   = "ba";
    unsigned int postgresql_port = 5432;

    // HTTP Server Config
    bool         http_server_enabled     = true;
    std::string  http_server_host        = "127.0.0.1";
    unsigned int http_server_port        = 8080;
    std::string  http_server_static_path = "http_static";
    std::string  http_server_token; // 网页管理访问令牌（留空表示不启用鉴权，公网监听时强烈建议填写）

    // Cache Warmup Config
    bool         enable_cache_warmup  = true; // 是否在启动时预热缓存
    unsigned int cache_worker_threads = 4;    // 缓存失效工作线程池大小

    // Cleanup Scheduler Config
    long long cleanup_interval_seconds = 60; // 定期清理任务的执行间隔（秒），默认为 1 分钟

    // Default Group Config
    std::string default_group_mode = "fallback"; // fallback 或 always
    std::string default_group = "default"; // 默认权限组名称（留空表示禁用默认组）
};

} // namespace config
} // namespace BA
