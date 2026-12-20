#include "http/HttpServer.h"

#include "command/Command.h"
#include "ll/api/event/EventBus.h"
#include "ll/api/event/player/PlayerDisconnectEvent.h"
#include "ll/api/event/player/PlayerJoinEvent.h"
#include "ll/api/service/Bedrock.h"
#include "ll/api/service/PlayerInfo.h"
#include "ll/api/thread/ServerThreadExecutor.h"
#include "mc/platform/UUID.h"
#include "mc/world/actor/player/Player.h"
#include "mc/world/level/Level.h"
#include "mod/MyMod.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <httplib.h>
#include <limits>
#include <nlohmann/json.hpp>
#include <set>
#include <unordered_map>
#include <unordered_set>

namespace BA {
namespace http {

namespace {

using json = nlohmann::json;

std::string toLowerCopy(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return value;
}

std::string trimCopy(std::string value) {
    auto isSpace = [](unsigned char ch) { return std::isspace(ch) != 0; };
    while (!value.empty() && isSpace(static_cast<unsigned char>(value.front()))) {
        value.erase(value.begin());
    }
    while (!value.empty() && isSpace(static_cast<unsigned char>(value.back()))) {
        value.pop_back();
    }
    return value;
}

bool constantTimeEquals(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    unsigned char diff = 0;
    for (size_t i = 0; i < a.size(); ++i) {
        diff |= static_cast<unsigned char>(a[i] ^ b[i]);
    }
    return diff == 0;
}

int hexVal(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

std::string guessContentType(const std::filesystem::path& filePath) {
    auto ext = toLowerCopy(filePath.extension().string());
    if (ext == ".html") return "text/html; charset=utf-8";
    if (ext == ".css") return "text/css; charset=utf-8";
    if (ext == ".js") return "application/javascript; charset=utf-8";
    if (ext == ".svg") return "image/svg+xml";
    if (ext == ".json") return "application/json; charset=utf-8";
    if (ext == ".png") return "image/png";
    if (ext == ".ico") return "image/x-icon";
    return "application/octet-stream";
}

bool readBinaryFile(const std::filesystem::path& filePath, std::string& outContent) {
    std::ifstream file(filePath, std::ios::binary);
    if (!file) return false;
    outContent.assign((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    return true;
}

long long currentUnixSeconds() {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch())
        .count();
}

json serializeRule(const permission::CompiledPermissionRule& rule) {
    return {
        {"pattern", rule.pattern},
        {"state",   rule.state},
        {"rule",    rule.state ? rule.pattern : ("-" + rule.pattern)},
    };
}

bool parseJsonBody(const httplib::Request& req, json& out) {
    if (req.body.empty()) return false;
    try {
        out = json::parse(req.body);
        return out.is_object();
    } catch (const std::exception&) {
        return false;
    }
}

} // namespace

HttpServer::HttpServer(ll::mod::NativeMod& self, const config::Config& config, permission::PermissionManager& pm)
: mSelf(self),
  mConfig(config),
  mPermissionManager(pm),
  mAuthToken(config.http_server_token) {}

HttpServer::~HttpServer() {
    stop();
}

void HttpServer::updateToken(std::string token) {
    std::lock_guard lock(mTokenMutex);
    mAuthToken = std::move(token);
}

bool HttpServer::hasAuthEnabled() const {
    std::lock_guard lock(mTokenMutex);
    return !mAuthToken.empty();
}

bool HttpServer::isAuthorized(const httplib::Request& req) const {
    std::string expected;
    {
        std::lock_guard lock(mTokenMutex);
        expected = mAuthToken;
    }
    if (expected.empty()) {
        return true;
    }
    std::string provided = req.get_header_value("X-BA-Token");
    if (provided.empty()) {
        auto auth = req.get_header_value("Authorization");
        constexpr std::string_view prefix = "Bearer ";
        if (auth.size() > prefix.size() && std::string_view(auth).substr(0, prefix.size()) == prefix) {
            provided = auth.substr(prefix.size());
        }
    }
    return constantTimeEquals(provided, expected);
}

std::string HttpServer::decodePathParam(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '%' && i + 2 < raw.size()) {
            int hi = hexVal(raw[i + 1]);
            int lo = hexVal(raw[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(raw[i]);
    }
    return out;
}

void HttpServer::applyCommonHeaders(httplib::Response& resp) {
    resp.set_header("Access-Control-Allow-Origin", "*");
    resp.set_header("Access-Control-Allow-Methods", "GET,POST,PUT,DELETE,OPTIONS");
    resp.set_header("Access-Control-Allow-Headers", "Content-Type,Authorization,X-BA-Token");
    resp.set_header("Cache-Control", "no-cache, no-store, must-revalidate");
}

void HttpServer::sendJsonResponse(httplib::Response& resp, const std::string& jsonBody, int statusCode) {
    resp.status = statusCode;
    applyCommonHeaders(resp);
    resp.set_content(jsonBody, "application/json; charset=utf-8");
}

void HttpServer::sendErrorResponse(httplib::Response& resp, const std::string& message, int statusCode) {
    json payload = {{"error", message}};
    sendJsonResponse(resp, payload.dump(), statusCode);
}

void HttpServer::sendPermissionError(httplib::Response& resp, const std::string& prefix) const {
    using R = permission::PermissionResult;
    int status;
    switch (mPermissionManager.lastResult()) {
    case R::GroupNotFound:
    case R::RuleNotFound:
    case R::ParentNotFound:
    case R::PlayerNotInGroup:
        status = 404;
        break;
    case R::InvalidRule:
    case R::InvalidDuration:
        status = 400;
        break;
    case R::DatabaseError:
        status = 500;
        break;
    default:
        status = 409;
        break;
    }
    sendErrorResponse(resp, prefix + mPermissionManager.lastResultMessage(), status);
}

void HttpServer::scheduleSoftEnumRefresh() const {
    try {
        ll::thread::ServerThreadExecutor::getDefault().execute([]() { BA::Command::RefreshSoftEnums(); });
    } catch (const std::exception& e) {
        mSelf.getLogger().debug("调度刷新命令软枚举失败: {}", e.what());
    }
}

void HttpServer::resolveStaticDirectory() {
    namespace fs = std::filesystem;
    std::vector<fs::path> candidates;
    fs::path              configured(mConfig.http_server_static_path);
    if (configured.is_absolute()) {
        candidates.push_back(configured);
    } else {
        candidates.push_back(mSelf.getModDir() / configured);
        candidates.push_back(mSelf.getConfigDir() / configured);
        candidates.push_back(fs::current_path() / configured);
    }
    candidates.push_back(mSelf.getModDir() / "http_static");
    candidates.push_back(fs::current_path() / "src" / "http_static");
    candidates.push_back(fs::current_path() / ".." / "src" / "http_static");

    for (const auto& candidate : candidates) {
        std::error_code ec;
        if (fs::is_directory(candidate, ec) && fs::is_regular_file(candidate / "index.html", ec)) {
            mStaticDir = fs::weakly_canonical(candidate, ec);
            if (ec) mStaticDir = candidate;
            mSelf.getLogger().info("网页管理静态资源目录: {}", mStaticDir.string());
            return;
        }
    }

    mStaticDir.clear();
    mSelf.getLogger().warn(
        "未找到网页管理静态文件目录（配置路径: '{}'），请确认 http_static 目录已正确放置。",
        mConfig.http_server_static_path
    );
}

void HttpServer::registerOnlinePlayerListeners() {
    auto& bus = ll::event::EventBus::getInstance();
    if (!mPlayerJoinListener) {
        mPlayerJoinListener = bus.emplaceListener<ll::event::player::PlayerJoinEvent>(
            [this](ll::event::player::PlayerJoinEvent& event) {
                if (event.isCancelled()) return;
                onPlayerJoin(event.self());
            },
            ll::event::EventPriority::Lowest
        );
    }
    if (!mPlayerDisconnectListener) {
        mPlayerDisconnectListener = bus.emplaceListener<ll::event::player::PlayerDisconnectEvent>(
            [this](ll::event::player::PlayerDisconnectEvent& event) { onPlayerDisconnect(event.self()); },
            ll::event::EventPriority::Lowest
        );
    }

    // 在服务端主线程初始化当前在线玩家快照（支持热加载或运行中启动）
    try {
        if (auto level = ll::service::getLevel()) {
            std::unordered_map<std::string, PlayerRecord> initial;
            level->forEachPlayer([&](Player& player) {
                std::string uuid = player.getUuid().asString();
                if (uuid.empty()) return true;
                PlayerRecord rec;
                rec.uuid      = uuid;
                rec.name      = player.getRealName();
                rec.xuid      = player.getXuid();
                rec.online    = true;
                initial[uuid] = std::move(rec);
                return true;
            });
            std::unique_lock lock(mOnlinePlayersMutex);
            mOnlinePlayers = std::move(initial);
        }
    } catch (const std::exception& e) {
        mSelf.getLogger().debug("初始化在线玩家快照失败: {}", e.what());
    }
}

void HttpServer::unregisterOnlinePlayerListeners() {
    auto& bus = ll::event::EventBus::getInstance();
    if (mPlayerJoinListener) {
        bus.removeListener<ll::event::player::PlayerJoinEvent>(mPlayerJoinListener);
        mPlayerJoinListener.reset();
    }
    if (mPlayerDisconnectListener) {
        bus.removeListener<ll::event::player::PlayerDisconnectEvent>(mPlayerDisconnectListener);
        mPlayerDisconnectListener.reset();
    }
    std::unique_lock lock(mOnlinePlayersMutex);
    mOnlinePlayers.clear();
}

void HttpServer::onPlayerJoin(Player& player) {
    std::string uuid = player.getUuid().asString();
    if (uuid.empty()) return;
    PlayerRecord rec;
    rec.uuid   = uuid;
    rec.name   = player.getRealName();
    rec.xuid   = player.getXuid();
    rec.online = true;
    std::unique_lock lock(mOnlinePlayersMutex);
    mOnlinePlayers[std::move(uuid)] = std::move(rec);
}

void HttpServer::onPlayerDisconnect(Player& player) {
    std::string uuid = player.getUuid().asString();
    if (uuid.empty()) return;
    std::unique_lock lock(mOnlinePlayersMutex);
    mOnlinePlayers.erase(uuid);
}

std::unordered_map<std::string, HttpServer::PlayerRecord> HttpServer::snapshotOnlinePlayers() const {
    std::shared_lock lock(mOnlinePlayersMutex);
    return mOnlinePlayers;
}

std::optional<HttpServer::PlayerRecord> HttpServer::findOnlinePlayer(const std::string& uuid) const {
    std::shared_lock lock(mOnlinePlayersMutex);
    auto             it = mOnlinePlayers.find(uuid);
    if (it != mOnlinePlayers.end()) {
        return it->second;
    }
    return std::nullopt;
}

std::vector<HttpServer::PlayerRecord> HttpServer::collectKnownPlayers() const {
    std::unordered_map<std::string, PlayerRecord> byUuid;

    try {
        auto& info = ll::service::PlayerInfo::getInstance();
        for (const auto& entry : info.entries()) {
            std::string uuid = entry.uuid.asString();
            if (uuid.empty()) continue;
            PlayerRecord rec;
            rec.uuid     = uuid;
            rec.name     = entry.name;
            rec.xuid     = entry.xuid;
            rec.online   = false;
            byUuid[uuid] = std::move(rec);
        }
    } catch (const std::exception& e) {
        mSelf.getLogger().debug("读取 PlayerInfo 列表失败: {}", e.what());
    }

    // 补充已在数据库权限组中记录的玩家（即使 PlayerInfo 中尚无记录）
    for (const auto& groupName : mPermissionManager.getAllGroups()) {
        for (const auto& uuid : mPermissionManager.getPlayersInGroup(groupName)) {
            if (uuid.empty()) continue;
            auto it = byUuid.find(uuid);
            if (it == byUuid.end()) {
                PlayerRecord rec;
                rec.uuid = uuid;
                if (mce::UUID::canParse(uuid)) {
                    if (auto entry = ll::service::PlayerInfo::getInstance().fromUuid(mce::UUID::fromString(uuid))) {
                        rec.name = entry->name;
                        rec.xuid = entry->xuid;
                    }
                }
                byUuid[uuid] = std::move(rec);
            }
        }
    }

    // 补充当前在线状态（从主线程事件维护的线程安全快照读取）
    for (auto& [uuid, onlineRec] : snapshotOnlinePlayers()) {
        byUuid[uuid] = std::move(onlineRec);
    }

    std::vector<PlayerRecord> result;
    result.reserve(byUuid.size());
    for (auto& [_, rec] : byUuid) {
        result.push_back(std::move(rec));
    }

    std::sort(result.begin(), result.end(), [](const PlayerRecord& a, const PlayerRecord& b) {
        if (a.online != b.online) return a.online > b.online;
        const std::string& nameA = a.name.empty() ? a.uuid : a.name;
        const std::string& nameB = b.name.empty() ? b.uuid : b.name;
        return toLowerCopy(nameA) < toLowerCopy(nameB);
    });
    return result;
}

std::optional<HttpServer::PlayerRecord> HttpServer::resolvePlayerInput(const std::string& input) const {
    const std::string cleaned = trimCopy(input);
    if (cleaned.empty()) return std::nullopt;

    if (mce::UUID::canParse(cleaned)) {
        mce::UUID    parsed = mce::UUID::fromString(cleaned);
        PlayerRecord rec;
        rec.uuid = parsed.asString();
        if (auto entry = ll::service::PlayerInfo::getInstance().fromUuid(parsed)) {
            rec.name = entry->name;
            rec.xuid = entry->xuid;
        }
        if (auto onlineRec = findOnlinePlayer(rec.uuid)) {
            rec = std::move(*onlineRec);
        }
        return rec;
    }

    if (auto entry = ll::service::PlayerInfo::getInstance().fromName(cleaned)) {
        PlayerRecord rec;
        rec.uuid = entry->uuid.asString();
        rec.name = entry->name;
        rec.xuid = entry->xuid;
        if (auto onlineRec = findOnlinePlayer(rec.uuid)) {
            rec = std::move(*onlineRec);
        }
        return rec;
    }

    const std::string lowerInput = toLowerCopy(cleaned);
    for (const auto& rec : collectKnownPlayers()) {
        if (toLowerCopy(rec.name) == lowerInput || toLowerCopy(rec.uuid) == lowerInput) {
            return rec;
        }
    }
    return std::nullopt;
}

void HttpServer::start() {
    if (!mConfig.http_server_enabled) {
        mSelf.getLogger().info("网页管理面板已在配置中关闭 (http_server_enabled = false)。");
        return;
    }
    if (mStarted.exchange(true)) {
        return;
    }

    resolveStaticDirectory();
    registerOnlinePlayerListeners();
    mServer = std::make_unique<httplib::Server>();
    setupRoutes();

    if (mConfig.http_server_host == "0.0.0.0" && !hasAuthEnabled()) {
        mSelf.getLogger().warn(
            "网页管理面板正在监听 0.0.0.0:{} 且未设置 http_server_token，建议在 config.json 中设置访问令牌或改为 127.0.0.1。",
            mConfig.http_server_port
        );
    }

    const std::string host = mConfig.http_server_host;
    const int         port = static_cast<int>(mConfig.http_server_port);
    const std::string displayHost = (host == "0.0.0.0") ? "127.0.0.1" : host;

    mHttpServerThread = std::thread([this, host, port, displayHost]() {
        mSelf.getLogger().info(
            "网页管理面板正在启动，访问地址：http://{}:{} (监听 {}:{})",
            displayHost,
            port,
            host,
            port
        );
        if (!mServer->listen(host, port)) {
            if (mStarted.load()) {
                mSelf.getLogger().error("网页管理 HTTP 服务器启动失败，请检查端口 {}:{} 是否被占用。", host, port);
            }
        }
    });
}

void HttpServer::stop() {
    if (!mStarted.exchange(false)) {
        return;
    }
    mSelf.getLogger().info("正在停止网页管理 HTTP 服务器...");
    if (mServer) {
        mServer->stop();
    }
    if (mHttpServerThread.joinable()) {
        mHttpServerThread.join();
    }
    unregisterOnlinePlayerListeners();
    mServer.reset();
    mSelf.getLogger().info("网页管理 HTTP 服务器已停止。");
}

void HttpServer::setupRoutes() {
    auto& svr = *mServer;

    // 统一前置拦截：处理 CORS 预检与 /api/* 令牌校验
    svr.set_pre_routing_handler([this](const httplib::Request& req, httplib::Response& resp) {
        if (req.method == "OPTIONS") {
            resp.status = 204;
            applyCommonHeaders(resp);
            resp.set_header("Access-Control-Max-Age", "86400");
            return httplib::Server::HandlerResponse::Handled;
        }

        if (req.path.starts_with("/api/") && req.path != "/api/auth/status") {
            if (!isAuthorized(req)) {
                sendErrorResponse(resp, "需要有效的访问令牌 (http_server_token)", 401);
                return httplib::Server::HandlerResponse::Handled;
            }
        }
        return httplib::Server::HandlerResponse::Unhandled;
    });

    // 静态文件分发
    auto serveStatic = [this](const std::string& relativePath, httplib::Response& resp) {
        if (mStaticDir.empty()) {
            resp.status = 503;
            resp.set_content(
                "<!DOCTYPE html><html lang=\"zh-CN\"><head><meta charset=\"UTF-8\"><title>Bedrock Authority</title></head>"
                "<body style=\"font-family:sans-serif;padding:40px;max-width:640px;margin:auto\">"
                "<h2>未找到网页静态文件目录</h2>"
                "<p>请确认 <code>http_static</code> 文件夹与模组位于同一目录，或在 <code>config.json</code> 中正确配置 <code>http_server_static_path</code>。</p>"
                "</body></html>",
                "text/html; charset=utf-8"
            );
            return;
        }

        if (relativePath.find("..") != std::string::npos || relativePath.find('\\') != std::string::npos) {
            resp.status = 403;
            return;
        }

        std::filesystem::path target = mStaticDir / relativePath;
        std::string           content;
        if (!std::filesystem::is_regular_file(target) || !readBinaryFile(target, content)) {
            resp.status = 404;
            resp.set_content("Not Found", "text/plain; charset=utf-8");
            return;
        }

        resp.status = 200;
        resp.set_header("Cache-Control", "no-cache");
        resp.set_content(std::move(content), guessContentType(target));
    };

    svr.Get("/", [serveStatic](const httplib::Request&, httplib::Response& resp) { serveStatic("index.html", resp); });
    for (const std::string& asset : std::vector<std::string>{"index.html", "style.css", "app.js", "logo.svg"}) {
        svr.Get("/" + asset, [serveStatic, asset](const httplib::Request&, httplib::Response& resp) {
            serveStatic(asset, resp);
        });
    }

    // 1. 认证状态检查
    svr.Get("/api/auth/status", [this](const httplib::Request& req, httplib::Response& resp) {
        json data = {
            {"authRequired", hasAuthEnabled()},
            {"authorized",   isAuthorized(req)},
        };
        sendJsonResponse(resp, data.dump(), 200);
    });

    // 2. 总览接口
    svr.Get("/api/overview", [this](const httplib::Request&, httplib::Response& resp) {
        const std::string defaultGroup = mPermissionManager.getDefaultGroup();
        const auto        groupNames   = mPermissionManager.getAllGroups();
        const auto        permDefs     = mPermissionManager.getAllPermissionDefinitions();
        const auto        players      = collectKnownPlayers();

        size_t onlineCount = 0;
        for (const auto& p : players) {
            if (p.online) ++onlineCount;
        }

        std::vector<json>               groupList;
        std::unordered_set<std::string> assignedPlayerSet;
        const auto                      now = currentUnixSeconds();

        for (const auto& name : groupNames) {
            auto details       = mPermissionManager.getGroupDetails(name);
            auto directPerms   = mPermissionManager.getDirectPermissionsOfGroup(name);
            auto effectivePerm = mPermissionManager.getPermissionsOfGroup(name);
            auto parents       = mPermissionManager.getDirectParentGroups(name);
            auto ancestors     = mPermissionManager.getAllAncestorGroups(name);
            auto members       = mPermissionManager.getPlayersInGroup(name);

            size_t activeMembers = 0;
            for (const auto& uuid : members) {
                auto expiry = mPermissionManager.getPlayerGroupExpirationTime(uuid, name);
                if (expiry && *expiry <= now) continue;
                ++activeMembers;
                assignedPlayerSet.insert(uuid);
            }

            groupList.push_back({
                {"id",                 details.id},
                {"name",               details.isValid ? details.name : name},
                {"description",        details.description},
                {"priority",           details.priority},
                {"isDefault",          (!defaultGroup.empty() && name == defaultGroup)},
                {"memberCount",        activeMembers},
                {"directPermCount",    directPerms.size()},
                {"effectivePermCount", effectivePerm.size()},
                {"directParents",      parents},
                {"ancestors",          ancestors},
                {"directPermissions",  directPerms},
            });
        }

        std::sort(groupList.begin(), groupList.end(), [](const json& a, const json& b) {
            int pa = a["priority"].get<int>();
            int pb = b["priority"].get<int>();
            if (pa != pb) return pa > pb;
            return toLowerCopy(a["name"].get<std::string>()) < toLowerCopy(b["name"].get<std::string>());
        });

        json data = {
            {"defaultGroup", defaultGroup},
            {"defaultGroupMode", mPermissionManager.alwaysApplyDefaultGroup() ? "always" : "fallback"},
            {"dbType",       mConfig.db_type},
            {"serverTime",   now},
            {"stats",
             {
                 {"groupCount",          groupNames.size()},
                 {"permissionCount",     permDefs.size()},
                 {"knownPlayerCount",    players.size()},
                 {"onlinePlayerCount",   onlineCount},
                 {"assignedPlayerCount", assignedPlayerSet.size()},
             }},
            {"groups",       groupList},
        };
        sendJsonResponse(resp, data.dump(), 200);
    });

    // 3. 权限组列表与创建
    svr.Get("/api/groups", [this](const httplib::Request&, httplib::Response& resp) {
        const std::string defaultGroup = mPermissionManager.getDefaultGroup();
        json              groups       = json::array();
        for (const auto& name : mPermissionManager.getAllGroups()) {
            auto details = mPermissionManager.getGroupDetails(name);
            groups.push_back({
                {"id",          details.id},
                {"name",        details.isValid ? details.name : name},
                {"description", details.description},
                {"priority",    details.priority},
                {"isDefault",   (!defaultGroup.empty() && name == defaultGroup)},
                {"memberCount", mPermissionManager.getPlayersInGroup(name).size()},
            });
        }
        json data = {{"defaultGroup", defaultGroup}, {"groups", groups}};
        sendJsonResponse(resp, data.dump(), 200);
    });

    svr.Post("/api/groups", [this](const httplib::Request& req, httplib::Response& resp) {
        json body;
        if (!parseJsonBody(req, body) || !body.contains("name") || !body["name"].is_string()) {
            sendErrorResponse(resp, "请提供有效的权限组名称", 400);
            return;
        }

        const std::string name = trimCopy(body["name"].get<std::string>());
        if (name.empty()) {
            sendErrorResponse(resp, "权限组名称不能为空", 400);
            return;
        }
        const std::string description =
            (body.contains("description") && body["description"].is_string()) ? body["description"].get<std::string>()
                                                                              : "";

        if (!mPermissionManager.createGroup(name, description)) {
            sendPermissionError(resp);
            return;
        }

        json warnings = json::array();
        if (body.contains("priority") && body["priority"].is_number_integer()
            && !mPermissionManager.setGroupPriority(name, body["priority"].get<int>()))
            warnings.push_back("优先级设置失败，" + mPermissionManager.lastResultMessage());
        if (body.contains("parents") && body["parents"].is_array()) {
            for (const auto& parent : body["parents"]) {
                if (parent.is_string() && !mPermissionManager.addGroupInheritance(name, parent.get<std::string>()))
                    warnings.push_back(parent.get<std::string>() + " 继承失败，" + mPermissionManager.lastResultMessage());
            }
        }
        scheduleSoftEnumRefresh();
        sendJsonResponse(resp, json({{"message", "权限组已创建"}, {"groupName", name}, {"warnings", warnings}}).dump(), 201);
    });

    // 4. 单个权限组详情
    svr.Get(R"(/api/groups/([^/]+))", [this](const httplib::Request& req, httplib::Response& resp) {
        const std::string groupName = decodePathParam(req.matches[1].str());
        auto              details   = mPermissionManager.getGroupDetails(groupName);
        if (!details.isValid) {
            sendErrorResponse(resp, "权限组不存在", 404);
            return;
        }

        const auto players = collectKnownPlayers();
        std::unordered_map<std::string, PlayerRecord> playerMap;
        for (const auto& p : players) playerMap[p.uuid] = p;

        json effectivePerms = json::array();
        for (const auto& rule : mPermissionManager.getPermissionsOfGroup(groupName)) {
            effectivePerms.push_back(serializeRule(rule));
        }

        json       membersJson = json::array();
        const auto now         = currentUnixSeconds();
        for (const auto& uuid : mPermissionManager.getPlayersInGroup(groupName)) {
            auto expiry = mPermissionManager.getPlayerGroupExpirationTime(uuid, groupName);
            if (expiry && *expiry <= now) continue;

            json m = {{"uuid", uuid}, {"name", ""}, {"xuid", ""}, {"online", false}};
            if (auto it = playerMap.find(uuid); it != playerMap.end()) {
                m["name"]   = it->second.name;
                m["xuid"]   = it->second.xuid;
                m["online"] = it->second.online;
            }
            if (expiry) {
                m["expirationTime"]   = *expiry;
                m["remainingSeconds"] = std::max<long long>(0, *expiry - now);
            } else {
                m["expirationTime"]   = nullptr;
                m["remainingSeconds"] = nullptr;
            }
            membersJson.push_back(std::move(m));
        }

        json data = {
            {"id",                   details.id},
            {"name",                 details.name},
            {"description",          details.description},
            {"priority",             details.priority},
            {"isDefault",            (mPermissionManager.getDefaultGroup() == details.name)},
            {"serverTime",           now},
            {"directPermissions",    mPermissionManager.getDirectPermissionsOfGroup(groupName)},
            {"effectivePermissions", effectivePerms},
            {"directParents",        mPermissionManager.getDirectParentGroups(groupName)},
            {"ancestors",            mPermissionManager.getAllAncestorGroups(groupName)},
            {"members",              membersJson},
        };
        sendJsonResponse(resp, data.dump(), 200);
    });

    // 5. 更新权限组属性
    svr.Put(R"(/api/groups/([^/]+))", [this](const httplib::Request& req, httplib::Response& resp) {
        const std::string groupName = decodePathParam(req.matches[1].str());
        if (!mPermissionManager.groupExists(groupName)) {
            sendErrorResponse(resp, "权限组不存在", 404);
            return;
        }

        json body;
        if (!parseJsonBody(req, body)) {
            sendErrorResponse(resp, "无效的 JSON 请求体", 400);
            return;
        }

        bool savedDescription = body.contains("description") && body["description"].is_string();
        if (savedDescription && !mPermissionManager.updateGroupDescription(groupName, body["description"].get<std::string>())) {
            sendPermissionError(resp, "描述保存失败，");
            return;
        }
        if (body.contains("priority") && body["priority"].is_number_integer()
            && !mPermissionManager.setGroupPriority(groupName, body["priority"].get<int>())) {
            sendPermissionError(resp, savedDescription ? "描述已保存，优先级更新失败，" : "优先级更新失败，");
            return;
        }
        sendJsonResponse(resp, json({{"message", "权限组设置已保存"}}).dump(), 200);
    });

    // 6. 删除权限组
    svr.Delete(R"(/api/groups/([^/]+))", [this](const httplib::Request& req, httplib::Response& resp) {
        const std::string groupName = decodePathParam(req.matches[1].str());
        if (!mPermissionManager.deleteGroup(groupName)) {
            sendPermissionError(resp);
            return;
        }
        scheduleSoftEnumRefresh();
        sendJsonResponse(resp, json({{"message", "权限组已删除"}}).dump(), 200);
    });

    // 7. 组权限规则：添加 / 移除
    svr.Post(R"(/api/groups/([^/]+)/permissions)", [this](const httplib::Request& req, httplib::Response& resp) {
        const std::string groupName = decodePathParam(req.matches[1].str());
        if (!mPermissionManager.groupExists(groupName)) {
            sendErrorResponse(resp, "权限组不存在", 404);
            return;
        }

        json body;
        if (!parseJsonBody(req, body)) {
            sendErrorResponse(resp, "无效的 JSON 请求体", 400);
            return;
        }

        std::vector<std::string> rules;
        if (body.contains("rule") && body["rule"].is_string()) {
            auto r = trimCopy(body["rule"].get<std::string>());
            if (!r.empty() && r != "-") rules.push_back(std::move(r));
        }
        if (body.contains("rules") && body["rules"].is_array()) {
            for (const auto& item : body["rules"]) {
                if (item.is_string()) {
                    auto r = trimCopy(item.get<std::string>());
                    if (!r.empty() && r != "-") rules.push_back(std::move(r));
                }
            }
        }

        if (rules.empty()) {
            sendErrorResponse(resp, "请提供至少一条有效的权限规则", 400);
            return;
        }

        size_t added = mPermissionManager.addPermissionsToGroup(groupName, rules);
        if (added == 0) {
            sendPermissionError(resp);
            return;
        }
        sendJsonResponse(resp, json({{"message", "权限规则已添加"}, {"added", added}}).dump(), 200);
    });

    svr.Post(R"(/api/groups/([^/]+)/permissions/remove)", [this](const httplib::Request& req, httplib::Response& resp) {
        const std::string groupName = decodePathParam(req.matches[1].str());
        if (!mPermissionManager.groupExists(groupName)) {
            sendErrorResponse(resp, "权限组不存在", 404);
            return;
        }

        json body;
        if (!parseJsonBody(req, body)) {
            sendErrorResponse(resp, "无效的 JSON 请求体", 400);
            return;
        }

        std::vector<std::string> rules;
        if (body.contains("rule") && body["rule"].is_string()) {
            auto r = trimCopy(body["rule"].get<std::string>());
            if (!r.empty()) rules.push_back(std::move(r));
        }
        if (body.contains("rules") && body["rules"].is_array()) {
            for (const auto& item : body["rules"]) {
                if (item.is_string()) {
                    auto r = trimCopy(item.get<std::string>());
                    if (!r.empty()) rules.push_back(std::move(r));
                }
            }
        }

        if (rules.empty()) {
            sendErrorResponse(resp, "请提供要移除的权限规则", 400);
            return;
        }

        size_t removed = mPermissionManager.removePermissionsFromGroup(groupName, rules);
        if (removed == 0) {
            sendPermissionError(resp);
            return;
        }
        sendJsonResponse(resp, json({{"message", "权限规则已移除"}, {"removed", removed}}).dump(), 200);
    });

    // 8. 组继承管理
    svr.Post(R"(/api/groups/([^/]+)/parents)", [this](const httplib::Request& req, httplib::Response& resp) {
        const std::string groupName = decodePathParam(req.matches[1].str());
        json              body;
        if (!parseJsonBody(req, body) || !body.contains("parent") || !body["parent"].is_string()) {
            sendErrorResponse(resp, "请指定要继承的父权限组", 400);
            return;
        }
        const std::string parent = trimCopy(body["parent"].get<std::string>());
        if (!mPermissionManager.addGroupInheritance(groupName, parent)) {
            sendPermissionError(resp);
            return;
        }
        sendJsonResponse(resp, json({{"message", "继承关系已添加"}}).dump(), 200);
    });

    svr.Delete(R"(/api/groups/([^/]+)/parents/([^/]+))", [this](const httplib::Request& req, httplib::Response& resp) {
        const std::string groupName  = decodePathParam(req.matches[1].str());
        const std::string parentName = decodePathParam(req.matches[2].str());
        if (!mPermissionManager.removeGroupInheritance(groupName, parentName)) {
            sendPermissionError(resp);
            return;
        }
        sendJsonResponse(resp, json({{"message", "继承关系已移除"}}).dump(), 200);
    });

    // 9. 默认权限组设置
    svr.Put("/api/settings/default-group", [](const httplib::Request& req, httplib::Response& resp) {
        json body;
        if (!parseJsonBody(req, body) || !body.contains("groupName") || !body["groupName"].is_string()) {
            sendErrorResponse(resp, "请提供 groupName 字段（空字符串表示禁用默认组）", 400);
            return;
        }
        const std::string groupName = trimCopy(body["groupName"].get<std::string>());
        const auto mode = body.contains("mode") && body["mode"].is_string() ? body["mode"].get<std::string>() : "";
        if (!mode.empty() && mode != "always" && mode != "fallback") {
            sendErrorResponse(resp, "模式必须为 always 或 fallback", 400);
            return;
        }
        if (!groupName.empty() && !permission::PermissionManager::getInstance().groupExists(groupName)) {
            sendErrorResponse(resp, "目标默认组不存在", 404);
            return;
        }
        if (!MyMod::getInstance().setDefaultGroupConfig(groupName, mode)) {
            sendErrorResponse(resp, "保存默认组配置失败，请检查服务端日志", 500);
            return;
        }
        sendJsonResponse(
            resp,
            json({
                {"message",      groupName.empty() ? "已禁用默认权限组" : "默认权限组已更新"},
                {"defaultGroup", groupName},
            })
                .dump(),
            200
        );
    });

    // 10. 重载配置与缓存
    svr.Post("/api/settings/reload", [this](const httplib::Request&, httplib::Response& resp) {
        if (!MyMod::getInstance().reload()) {
            sendErrorResponse(resp, "重载失败，请检查 config.json 与服务端日志", 500);
            return;
        }
        scheduleSoftEnumRefresh();
        sendJsonResponse(resp, json({{"message", "已重载权限缓存和运行时配置"}}).dump(), 200);
    });

    // 11. 权限节点库
    svr.Get("/api/permissions", [this](const httplib::Request&, httplib::Response& resp) {
        json list = json::array();
        for (const auto& def : mPermissionManager.getAllPermissionDefinitions()) {
            list.push_back({
                {"name",         def.name},
                {"description",  def.description},
                {"defaultValue", def.defaultValue},
            });
        }
        sendJsonResponse(resp, json({{"permissions", list}}).dump(), 200);
    });

    svr.Post("/api/permissions", [this](const httplib::Request& req, httplib::Response& resp) {
        json body;
        if (!parseJsonBody(req, body) || !body.contains("name") || !body["name"].is_string()) {
            sendErrorResponse(resp, "请提供权限节点名称", 400);
            return;
        }
        const std::string name = trimCopy(body["name"].get<std::string>());
        if (name.empty()) {
            sendErrorResponse(resp, "权限节点名称不能为空", 400);
            return;
        }
        const std::string desc =
            (body.contains("description") && body["description"].is_string()) ? body["description"].get<std::string>()
                                                                              : "";
        const bool defaultVal =
            (body.contains("defaultValue") && body["defaultValue"].is_boolean()) ? body["defaultValue"].get<bool>()
                                                                                 : false;

        if (!mPermissionManager.registerPermission(name, desc, defaultVal)) {
            sendPermissionError(resp);
            return;
        }
        scheduleSoftEnumRefresh();
        sendJsonResponse(resp, json({{"message", "权限节点已保存"}, {"name", name}}).dump(), 201);
    });

    // 12. 已知玩家列表
    svr.Get("/api/players", [this](const httplib::Request& req, httplib::Response& resp) {
        const std::string query        = req.has_param("q") ? toLowerCopy(trimCopy(req.get_param_value("q"))) : "";
        const std::string defaultGroup = mPermissionManager.getDefaultGroup();
        const auto        now          = currentUnixSeconds();

        json list = json::array();
        for (const auto& player : collectKnownPlayers()) {
            if (!query.empty()) {
                const bool matchName = toLowerCopy(player.name).find(query) != std::string::npos;
                const bool matchUuid = toLowerCopy(player.uuid).find(query) != std::string::npos;
                if (!matchName && !matchUuid) continue;
            }

            auto        groups = mPermissionManager.getPlayerGroupsWithPriorities(player.uuid);
            std::unordered_set<std::string> expSet;
            for (const auto& entry : mPermissionManager.getExplicitPlayerGroups(player.uuid)) expSet.insert(entry.name);

            json groupsJson = json::array();
            for (const auto& g : groups) {
                json gj = {
                    {"name",       g.name},
                    {"priority",   g.priority},
                    {"isExplicit", (expSet.count(g.name) > 0)},
                };
                if (g.expirationTime) {
                    gj["expirationTime"]   = *g.expirationTime;
                    gj["remainingSeconds"] = std::max<long long>(0, *g.expirationTime - now);
                } else {
                    gj["expirationTime"]   = nullptr;
                    gj["remainingSeconds"] = nullptr;
                }
                groupsJson.push_back(std::move(gj));
            }

            list.push_back({
                {"uuid",             player.uuid},
                {"name",             player.name},
                {"xuid",             player.xuid},
                {"online",           player.online},
                {"usingDefaultOnly", expSet.empty() && !defaultGroup.empty()},
                {"groups",           groupsJson},
            });
        }

        sendJsonResponse(resp, json({{"serverTime", now}, {"players", list}}).dump(), 200);
    });

    // 13. 玩家详情
    svr.Get(R"(/api/players/([^/]+))", [this](const httplib::Request& req, httplib::Response& resp) {
        const std::string identifier = decodePathParam(req.matches[1].str());
        auto              resolved   = resolvePlayerInput(identifier);
        if (!resolved) {
            sendErrorResponse(resp, "未找到该玩家，请输入在线/历史玩家名或完整 UUID", 404);
            return;
        }

        const std::string& uuid         = resolved->uuid;
        const std::string  defaultGroup = mPermissionManager.getDefaultGroup();
        const auto         now          = currentUnixSeconds();

        std::unordered_set<std::string> explicitGroups;
        for (const auto& entry : mPermissionManager.getExplicitPlayerGroups(uuid)) explicitGroups.insert(entry.name);

        json groupsJson = json::array();
        for (const auto& g : mPermissionManager.getPlayerGroupsWithPriorities(uuid)) {
            json gj = {
                {"id",          g.id},
                {"name",        g.name},
                {"description", g.description},
                {"priority",    g.priority},
                {"isExplicit",  (explicitGroups.count(g.name) > 0)},
            };
            if (g.expirationTime) {
                gj["expirationTime"]   = *g.expirationTime;
                gj["remainingSeconds"] = std::max<long long>(0, *g.expirationTime - now);
            } else {
                gj["expirationTime"]   = nullptr;
                gj["remainingSeconds"] = nullptr;
            }
            groupsJson.push_back(std::move(gj));
        }

        json permsJson = json::array();
        for (const auto& rule : mPermissionManager.getAllPermissionsForPlayer(uuid)) {
            permsJson.push_back(serializeRule(rule));
        }

        json data = {
            {"uuid",                 resolved->uuid},
            {"name",                 resolved->name},
            {"xuid",                 resolved->xuid},
            {"online",               resolved->online},
            {"serverTime",           now},
            {"defaultGroup",         defaultGroup},
            {"usingDefaultOnly",     explicitGroups.empty() && !defaultGroup.empty()},
            {"groups",               groupsJson},
            {"effectivePermissions", permsJson},
        };
        sendJsonResponse(resp, data.dump(), 200);
    });

    // 14. 玩家加入权限组 / 更新过期时间
    svr.Post(R"(/api/players/([^/]+)/groups)", [this](const httplib::Request& req, httplib::Response& resp) {
        const std::string identifier = decodePathParam(req.matches[1].str());
        auto              resolved   = resolvePlayerInput(identifier);
        if (!resolved) {
            sendErrorResponse(resp, "未找到该玩家，请检查玩家名或 UUID", 404);
            return;
        }

        json body;
        if (!parseJsonBody(req, body) || !body.contains("groupName") || !body["groupName"].is_string()) {
            sendErrorResponse(resp, "请指定要加入的权限组", 400);
            return;
        }

        const std::string groupName       = trimCopy(body["groupName"].get<std::string>());
        long long         durationSeconds = 0;
        if (body.contains("durationSeconds") && body["durationSeconds"].is_number_integer()) {
            durationSeconds = body["durationSeconds"].get<long long>();
        }
        if (durationSeconds < 0 || (body.contains("durationSeconds") && !body["durationSeconds"].is_number_integer())) {
            sendErrorResponse(resp, "时长必须是非负整数秒", 400);
            return;
        }

        const auto now = currentUnixSeconds();
        if (durationSeconds > std::numeric_limits<long long>::max() - now) {
            sendErrorResponse(resp, "过期时长超出允许范围", 400);
            return;
        }

        if (!mPermissionManager.addPlayerToGroup(resolved->uuid, groupName, durationSeconds)) {
            sendPermissionError(resp);
            return;
        }

        sendJsonResponse(
            resp,
            json({
                {"message",   "玩家权限组已更新"},
                {"uuid",      resolved->uuid},
                {"name",      resolved->name},
                {"groupName", groupName},
            })
                .dump(),
            200
        );
    });

    // 15. 更新玩家在指定组的过期时间
    svr.Put(
        R"(/api/players/([^/]+)/groups/([^/]+)/expiry)",
        [this](const httplib::Request& req, httplib::Response& resp) {
            const std::string identifier = decodePathParam(req.matches[1].str());
            const std::string groupName  = decodePathParam(req.matches[2].str());
            auto              resolved   = resolvePlayerInput(identifier);
            if (!resolved) {
                sendErrorResponse(resp, "未找到该玩家", 404);
                return;
            }

            json body;
            if (!parseJsonBody(req, body) || !body.contains("durationSeconds")
                || !body["durationSeconds"].is_number_integer()) {
                sendErrorResponse(resp, "请提供有效的 durationSeconds（0 表示永久）", 400);
                return;
            }

            long long durationSeconds = body["durationSeconds"].get<long long>();
            using permission::ExpiryAction;
            auto action = ExpiryAction::Set;
            if (body.contains("action")) {
                if (body["action"] == "extend") action = ExpiryAction::Extend;
                else if (body["action"] == "reduce") action = ExpiryAction::Reduce;
                else if (body["action"] != "set") {
                    sendErrorResponse(resp, "不支持的有效期操作", 400);
                    return;
                }
            }
            if (!mPermissionManager.changePlayerGroupExpiry(resolved->uuid, groupName, action, durationSeconds)) {
                sendPermissionError(resp);
                return;
            }
            const char* message = action == ExpiryAction::Extend ? "已延长有效期" :
                action == ExpiryAction::Reduce ? "已缩短有效期" : durationSeconds ? "已重新设置有效期" : "已设为永久成员";
            sendJsonResponse(resp, json({{"message", message}}).dump(), 200);
        }
    );

    // 16. 将玩家移出权限组
    svr.Delete(
        R"(/api/players/([^/]+)/groups/([^/]+))",
        [this](const httplib::Request& req, httplib::Response& resp) {
            const std::string identifier = decodePathParam(req.matches[1].str());
            const std::string groupName  = decodePathParam(req.matches[2].str());
            auto              resolved   = resolvePlayerInput(identifier);
            if (!resolved) {
                sendErrorResponse(resp, "未找到该玩家", 404);
                return;
            }

            if (!mPermissionManager.removePlayerFromGroup(resolved->uuid, groupName)) {
                sendPermissionError(resp);
                return;
            }
            sendJsonResponse(resp, json({{"message", "已将玩家移出权限组"}}).dump(), 200);
        }
    );

    // 17. 实时权限检测与原因解释
    svr.Get("/api/check", [this](const httplib::Request& req, httplib::Response& resp) {
        const std::string playerArg = req.has_param("player") ? trimCopy(req.get_param_value("player")) : "";
        const std::string nodeArg   = req.has_param("node") ? trimCopy(req.get_param_value("node")) : "";
        if (playerArg.empty() || nodeArg.empty()) {
            sendErrorResponse(resp, "请同时提供玩家（名称或 UUID）和权限节点", 400);
            return;
        }

        auto resolved = resolvePlayerInput(playerArg);
        if (!resolved) {
            sendErrorResponse(resp, "未找到该玩家，请输入曾进服的玩家名或完整 UUID", 404);
            return;
        }

        const auto info = mPermissionManager.explainPermission(resolved->uuid, nodeArg);
        json groups = json::array(), matches = json::array();
        for (const auto& g : info.groups)
            groups.push_back({{"name", g.name}, {"priority", g.priority}, {"automatic", info.automaticGroup == g.name}});
        for (const auto& m : info.matches) {
            matches.push_back({
                {"pattern", m.pattern}, {"state", m.state}, {"rule", m.state ? m.pattern : "-" + m.pattern},
                {"group", m.group}, {"priority", m.priority}, {"path", m.path}, {"reason", m.reason}
            });
        }
        using permission::PermissionSource;
        json data = {
            {"allowed", info.allowed}, {"node", nodeArg}, {"explanation", info.explanation},
            {"reasonType", info.source == PermissionSource::Rule ? "rule" :
                info.source == PermissionSource::DefaultValue ? "default" : "unregistered"},
            {"matchedRule", matches.empty() ? json(nullptr) : matches.front()},
            {"matches", matches},
            {"player", {{"uuid", resolved->uuid}, {"name", resolved->name}, {"online", resolved->online}, {"groups", groups}}}
        };

        sendJsonResponse(resp, data.dump(), 200);
    });
}

} // namespace http
} // namespace BA
