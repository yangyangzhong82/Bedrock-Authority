#include "mod/ScriptApi.h"

#include "ll/api/io/Logger.h"
#include "ll/api/mod/NativeMod.h"
#include "permission/PermissionManager.h"

#include <algorithm>
#include <chrono>
#include <nlohmann/json.hpp>
#include <set>

#ifdef BA_WITH_LEGACY_REMOTE_CALL
#include <Windows.h>
#include <RemoteCallAPI.h>
#endif

namespace BA {
namespace {

using json = nlohmann::json;
using permission::CompiledPermissionRule;
using permission::GroupDetails;
using permission::PermissionManager;

long long currentUnixSeconds() {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch()
    ).count();
}

json serializeGroupDetails(const GroupDetails& group) {
    return {
        {"id", group.id},
        {"name", group.name},
        {"description", group.description},
        {"priority", group.priority},
        {"isValid", group.isValid},
        {"expirationTime", group.expirationTime ? json(*group.expirationTime) : json(nullptr)},
    };
}

json serializeDetailedRules(
    PermissionManager& manager,
    const std::vector<CompiledPermissionRule>& rules,
    const std::set<std::string>& sourceGroups
) {
    json result = json::array();
    for (const auto& rule : rules) {
        std::string source = "default";
        int priority = 0;
        bool found = false;
        for (const auto& groupName : sourceGroups) {
            auto group = manager.getGroupDetails(groupName);
            for (const auto& directRule : manager.getDirectPermissionsOfGroup(groupName)) {
                const bool deny = !directRule.empty() && directRule.front() == '-';
                const std::string pattern = deny ? directRule.substr(1) : directRule;
                if (pattern != rule.pattern || !group.isValid || (deny == rule.state)) continue;
                if (!found || group.priority > priority || (group.priority == priority && deny && rule.state)) {
                    source = groupName;
                    priority = group.priority;
                    found = true;
                }
            }
        }
        result.push_back({{"node", rule.pattern}, {"value", rule.state}, {"source", source}, {"priority", priority}});
    }
    return result;
}

} // namespace

void registerScriptApi() {
#ifdef BA_WITH_LEGACY_REMOTE_CALL
    if (!GetModuleHandleW(L"LegacyRemoteCall.dll")) {
        ll::mod::NativeMod::current()->getLogger().debug("LegacyRemoteCall 未加载，跳过 JS API 导出。");
        return;
    }

    using permission::PermissionManager;
    auto& pm = PermissionManager::getInstance();

    RemoteCall::exportAs("BA", "registerPermission", [&pm](std::string name, std::string description, bool defaultValue) {
        return pm.registerPermission(name, description, defaultValue);
    });
    RemoteCall::exportAs("BA", "permissionExists", [&pm](std::string name) { return pm.permissionExists(name); });
    RemoteCall::exportAs("BA", "getAllPermissions", [&pm]() { return pm.getAllPermissions(); });
    RemoteCall::exportAs("BA", "getAllPermissionDefinitions", [&pm]() {
        json definitions = json::array();
        for (const auto& definition : pm.getAllPermissionDefinitions()) {
            definitions.push_back({
                {"name", definition.name},
                {"description", definition.description},
                {"defaultValue", definition.defaultValue},
            });
        }
        return definitions.dump();
    });
    RemoteCall::exportAs("BA", "createGroup", [&pm](std::string name, std::string description) {
        return pm.createGroup(name, description);
    });
    RemoteCall::exportAs("BA", "groupExists", [&pm](std::string name) { return pm.groupExists(name); });
    RemoteCall::exportAs("BA", "getAllGroups", [&pm]() { return pm.getAllGroups(); });
    RemoteCall::exportAs("BA", "deleteGroup", [&pm](std::string name) { return pm.deleteGroup(name); });
    RemoteCall::exportAs("BA", "addPermissionToGroup", [&pm](std::string group, std::string permission) {
        return pm.addPermissionToGroup(group, permission);
    });
    RemoteCall::exportAs("BA", "removePermissionFromGroup", [&pm](std::string group, std::string permission) {
        return pm.removePermissionFromGroup(group, permission);
    });
    RemoteCall::exportAs("BA", "getDirectPermissionsOfGroup", [&pm](std::string group) {
        return pm.getDirectPermissionsOfGroup(group);
    });
    RemoteCall::exportAs("BA", "getPermissionsOfGroup", [&pm](std::string group) {
        std::vector<std::string> patterns;
        for (const auto& rule : pm.getPermissionsOfGroup(group)) patterns.push_back(rule.pattern);
        return patterns;
    });
    RemoteCall::exportAs("BA", "getPermissionsOfGroupDetailed", [&pm](std::string group) {
        std::set<std::string> sourceGroups{group};
        for (const auto& ancestor : pm.getAllAncestorGroups(group)) sourceGroups.insert(ancestor);
        return serializeDetailedRules(pm, pm.getPermissionsOfGroup(group), sourceGroups).dump();
    });
    RemoteCall::exportAs("BA", "getGroupDetails", [&pm](std::string group) {
        return serializeGroupDetails(pm.getGroupDetails(group)).dump();
    });
    RemoteCall::exportAs("BA", "addGroupInheritance", [&pm](std::string group, std::string parent) {
        return pm.addGroupInheritance(group, parent);
    });
    RemoteCall::exportAs("BA", "removeGroupInheritance", [&pm](std::string group, std::string parent) {
        return pm.removeGroupInheritance(group, parent);
    });
    RemoteCall::exportAs("BA", "getParentGroups", [&pm](std::string group) {
        return pm.getDirectParentGroups(group);
    });
    RemoteCall::exportAs("BA", "getAllAncestorGroups", [&pm](std::string group) {
        return pm.getAllAncestorGroups(group);
    });
    RemoteCall::exportAs("BA", "setGroupPriority", [&pm](std::string group, int priority) {
        return pm.setGroupPriority(group, priority);
    });
    RemoteCall::exportAs("BA", "getGroupPriority", [&pm](std::string group) { return pm.getGroupPriority(group); });
    RemoteCall::exportAs("BA", "getDefaultGroup", [&pm]() { return pm.getDefaultGroup(); });
    RemoteCall::exportAs("BA", "addPlayerToGroup", [&pm](std::string uuid, std::string group) {
        return pm.addPlayerToGroup(uuid, group);
    });
    RemoteCall::exportAs("BA", "addPlayerToGroupTimed", [&pm](std::string uuid, std::string group, long long durationSeconds) {
        return pm.addPlayerToGroup(uuid, group, durationSeconds);
    });
    RemoteCall::exportAs("BA", "extendPlayerGroup", [&pm](std::string uuid, std::string group, long long seconds) {
        return pm.changePlayerGroupExpiry(uuid, group, permission::ExpiryAction::Extend, seconds);
    });
    RemoteCall::exportAs("BA", "getPlayerGroupExpirationTime", [&pm](std::string uuid, std::string group) {
        auto expiration = pm.getPlayerGroupExpirationTime(uuid, group);
        return expiration ? json(*expiration).dump() : std::string("null");
    });
    RemoteCall::exportAs("BA", "getPlayerGroupRemainingTime", [&pm](std::string uuid, std::string group) {
        auto expiration = pm.getPlayerGroupExpirationTime(uuid, group);
        return expiration ? json(std::max<long long>(0, *expiration - currentUnixSeconds())).dump() : std::string("null");
    });
    RemoteCall::exportAs("BA", "setPlayerGroupExpirationTime", [&pm](std::string uuid, std::string group, long long durationSeconds) {
        return pm.setPlayerGroupExpirationTime(uuid, group, durationSeconds);
    });
    RemoteCall::exportAs("BA", "removePlayerFromGroup", [&pm](std::string uuid, std::string group) {
        return pm.removePlayerFromGroup(uuid, group);
    });
    RemoteCall::exportAs("BA", "getPlayerGroups", [&pm](std::string uuid) { return pm.getPlayerGroups(uuid); });
    RemoteCall::exportAs("BA", "getPlayerGroupDetails", [&pm](std::string uuid) {
        json groups = json::array();
        const auto now = currentUnixSeconds();
        for (const auto& group : pm.getPlayerGroupsWithPriorities(uuid)) {
            auto details = serializeGroupDetails(group);
            if (group.expirationTime) {
                details["remainingSeconds"] = std::max<long long>(0, *group.expirationTime - now);
            } else {
                details["remainingSeconds"] = nullptr;
            }
            groups.push_back(std::move(details));
        }
        return groups.dump();
    });
    RemoteCall::exportAs("BA", "getPlayerGroupIds", [&pm](std::string uuid) {
        return pm.getPlayerGroupIds(uuid);
    });
    RemoteCall::exportAs("BA", "getPlayersInGroup", [&pm](std::string group) {
        return pm.getPlayersInGroup(group);
    });
    RemoteCall::exportAs("BA", "getAllPermissionsForPlayer", [&pm](std::string uuid) {
        std::vector<std::string> patterns;
        for (const auto& rule : pm.getAllPermissionsForPlayer(uuid)) patterns.push_back(rule.pattern);
        return patterns;
    });
    RemoteCall::exportAs("BA", "getAllPermissionsForPlayerDetailed", [&pm](std::string uuid) {
        std::set<std::string> sourceGroups;
        for (const auto& group : pm.getPlayerGroupsWithPriorities(uuid)) {
            sourceGroups.insert(group.name);
            for (const auto& ancestor : pm.getAllAncestorGroups(group.name)) sourceGroups.insert(ancestor);
        }
        return serializeDetailedRules(pm, pm.getAllPermissionsForPlayer(uuid), sourceGroups).dump();
    });
    RemoteCall::exportAs("BA", "hasPermission", [&pm](std::string uuid, std::string permission) {
        return pm.hasPermission(uuid, permission);
    });
    RemoteCall::exportAs("BA", "hasPermissions", [&pm](std::string uuid, std::vector<std::string> permissions) {
        json results = json::object();
        for (const auto& permission : permissions) results[permission] = pm.hasPermission(uuid, permission);
        return results.dump();
    });
    RemoteCall::exportAs("BA", "explainPermission", [&pm](std::string uuid, std::string node) {
        const auto explanation = pm.explainPermission(uuid, node);
        json groups = json::array();
        for (const auto& group : explanation.groups) groups.push_back(serializeGroupDetails(group));
        json matches = json::array();
        for (const auto& match : explanation.matches) {
            matches.push_back({
                {"pattern", match.pattern}, {"value", match.state}, {"source", match.group},
                {"priority", match.priority}, {"path", match.path}, {"reason", match.reason},
            });
        }
        const char* source = explanation.source == permission::PermissionSource::Rule ? "rule"
            : explanation.source == permission::PermissionSource::DefaultValue ? "default" : "unregistered";
        return json{
            {"allowed", explanation.allowed}, {"source", source}, {"groups", groups},
            {"automaticGroup", explanation.automaticGroup}, {"matches", matches},
            {"explanation", explanation.explanation},
        }.dump();
    });
    RemoteCall::exportAs("BA", "getApiVersion", []() { return 1; });

    ll::mod::NativeMod::current()->getLogger().info("已导出 Bedrock Authority JS API。");
#endif
}

} // namespace BA
