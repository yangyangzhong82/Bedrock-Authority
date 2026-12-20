#pragma once

#include "config/Config.h"
#include "ll/api/event/ListenerBase.h"
#include "ll/api/mod/NativeMod.h"
#include "permission/PermissionManager.h"
#include <atomic>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

class Player;

namespace httplib {
class Server;
struct Request;
struct Response;
} // namespace httplib

namespace BA {
namespace http {

class HttpServer {
public:
    HttpServer(ll::mod::NativeMod& self, const config::Config& config, permission::PermissionManager& pm);
    ~HttpServer();

    void start();
    void stop();
    void updateToken(std::string token);

private:
    struct PlayerRecord {
        std::string uuid;
        std::string name;
        std::string xuid;
        bool        online = false;
    };

    ll::mod::NativeMod&              mSelf;
    const config::Config&            mConfig;
    permission::PermissionManager&   mPermissionManager;
    std::unique_ptr<httplib::Server> mServer;
    std::thread                      mHttpServerThread;
    std::atomic<bool>                mStarted{false};
    mutable std::mutex               mTokenMutex;
    std::string                      mAuthToken;
    std::filesystem::path            mStaticDir;
    mutable std::shared_mutex                    mOnlinePlayersMutex;
    std::unordered_map<std::string, PlayerRecord> mOnlinePlayers;
    ll::event::ListenerPtr                       mPlayerJoinListener;
    ll::event::ListenerPtr                       mPlayerDisconnectListener;

    void setupRoutes();
    void resolveStaticDirectory();
    void registerOnlinePlayerListeners();
    void unregisterOnlinePlayerListeners();
    void onPlayerJoin(Player& player);
    void onPlayerDisconnect(Player& player);
    std::unordered_map<std::string, PlayerRecord> snapshotOnlinePlayers() const;
    std::optional<PlayerRecord>                   findOnlinePlayer(const std::string& uuid) const;
    bool isAuthorized(const httplib::Request& req) const;
    bool hasAuthEnabled() const;

    std::vector<PlayerRecord>   collectKnownPlayers() const;
    std::optional<PlayerRecord> resolvePlayerInput(const std::string& input) const;
    void                        scheduleSoftEnumRefresh() const;

    static std::string decodePathParam(const std::string& raw);
    static void        applyCommonHeaders(httplib::Response& resp);
    static void        sendJsonResponse(httplib::Response& resp, const std::string& jsonBody, int statusCode);
    static void        sendErrorResponse(httplib::Response& resp, const std::string& message, int statusCode);
    void sendPermissionError(httplib::Response& resp, const std::string& prefix = {}) const;
};

} // namespace http
} // namespace BA
