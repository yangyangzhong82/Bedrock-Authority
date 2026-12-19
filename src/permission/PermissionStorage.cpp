#include "permission/PermissionStorage.h"
#include "permission/PermissionKey.h"
#include <limits>
#include <chrono>
#include "db/IDatabase.h"
#include "ll/api/io/Logger.h"
#include "ll/api/mod/NativeMod.h"
#include <string> 
#include <vector> 
#include <unordered_map> 
#include <set> 

namespace BA {
namespace permission {
namespace internal {


/**
 * @brief 权限存储类的构造函数。
 * @param db 数据库接口指针。
 */
PermissionStorage::PermissionStorage(db::IDatabase* db) : m_db(db) {}

/**
 * @brief 确保所有必要的数据库表都已创建。
 * @return 如果所有表都已成功创建或存在，则返回 true；否则返回 false。
 */
bool PermissionStorage::ensureTables() {
    auto& logger = ::ll::mod::NativeMod::current()->getLogger();
    logger.debug("存储: 正在确保数据库表存在...");

    bool tablesReady = true;
    auto executeAndLog = [&](const std::string& sql, const std::string& description) {
        if (!m_db) return false;
        bool success = m_db->execute(sql);
        if (!success && sql.starts_with("CREATE TABLE")) tablesReady = false;
        logger.debug(
            "存储: 对于 '{}', 执行 SQL: '{}'. 结果: {}",
            description,
            sql,
            success ? "成功" : "失败"
        );
        return success;
    };

    if (!m_db) {
        logger.error("存储: 数据库未初始化。");
        return false;
    }

    executeAndLog(
        m_db->getCreateTableSql(
            "permissions",
            "id " + m_db->getAutoIncrementPrimaryKeyDefinition()
                + ", "
                  "name VARCHAR(255) UNIQUE NOT NULL, "
                  "description TEXT, "
                  "default_value INT NOT NULL DEFAULT 0"
        ),
        "创建权限表"
    );

    // 兼容旧版本：如果 permissions 旧表缺少字段则尝试补列（已存在时可能返回失败日志，可忽略）
    executeAndLog(
        m_db->getAddColumnSql("permissions", "description", "TEXT"),
        "为 permissions 表添加 description 列"
    );
    executeAndLog(
        m_db->getAddColumnSql("permissions", "default_value", "INT NOT NULL DEFAULT 0"),
        "为 permissions 表添加 default_value 列"
    );

    executeAndLog(
        m_db->getCreateTableSql(
            "permission_groups",
            "id " + m_db->getAutoIncrementPrimaryKeyDefinition()
                + ", "
                  "name VARCHAR(255) UNIQUE NOT NULL, "
                  "description TEXT, "
                  "priority INT NOT NULL DEFAULT 0"
        ), // 直接在此处添加优先级字段
        "创建权限组表"
    );

    executeAndLog(
        m_db->getCreateTableSql(
            "group_permissions",
            "group_id INT NOT NULL, "
            "permission_rule VARCHAR(255) NOT NULL, "
            "PRIMARY KEY (group_id, permission_rule), "
            "FOREIGN KEY (group_id) REFERENCES permission_groups(id) ON DELETE CASCADE"
        ),
        "创建组权限表"
    );
    executeAndLog(
        m_db->getCreateTableSql(
            "group_inheritance",
            "group_id INT NOT NULL, "
            "parent_group_id INT NOT NULL, "
            "PRIMARY KEY (group_id, parent_group_id), "
            "FOREIGN KEY (group_id) REFERENCES permission_groups(id) ON DELETE CASCADE, "
            "FOREIGN KEY (parent_group_id) REFERENCES permission_groups(id) ON DELETE CASCADE"
        ),
        "创建组继承表"
    );
    executeAndLog(
        m_db->getCreateTableSql(
            "player_groups",
            "player_uuid VARCHAR(36) NOT NULL, "
            "group_id INT NOT NULL, "
            "expiry_timestamp BIGINT NULL DEFAULT NULL, "
            "PRIMARY KEY (player_uuid, group_id), "
            "FOREIGN KEY (group_id) REFERENCES permission_groups(id) ON DELETE CASCADE"
        ),
        "创建玩家组表"
    );

    // 确保 player_groups 表有 expiry_timestamp 列
    executeAndLog(
        m_db->getAddColumnSql("player_groups", "expiry_timestamp", "BIGINT NULL DEFAULT NULL"),
        "为 player_groups 表添加 expiry_timestamp 列"
    );
    if (m_db->getType() == db::DatabaseType::SQLite) {
        executeAndLog(
            "UPDATE player_groups SET expiry_timestamp = NULL WHERE expiry_timestamp = '';",
            "修正旧版 SQLite 的空字符串过期时间"
        );
    }

    // 索引
    executeAndLog(
        m_db->getCreateIndexSql("idx_permissions_name", "permissions", "name"),
        "在 permissions.name 上创建索引"
    );
    executeAndLog(
        m_db->getCreateIndexSql("idx_permission_groups_name", "permission_groups", "name"),
        "在 permission_groups.name 上创建索引"
    );
    executeAndLog(
        m_db->getCreateIndexSql("idx_player_groups_uuid", "player_groups", "player_uuid"),
        "在 player_groups.player_uuid 上创建索引"
    );
    executeAndLog(
        m_db->getCreateIndexSql("idx_group_permissions_group_id", "group_permissions", "group_id"),
        "在 group_permissions.group_id 上创建索引"
    );

    executeAndLog(
        m_db->getCreateIndexSql("idx_group_inheritance_group_id", "group_inheritance", "group_id"),
        "在 group_inheritance.group_id 上创建索引"
    );
    executeAndLog(
        m_db->getCreateIndexSql("idx_group_inheritance_parent_group_id", "group_inheritance", "parent_group_id"),
        "在 group_inheritance.parent_group_id 上创建索引"
    );

    executeAndLog(
        m_db->getCreateIndexSql("idx_player_groups_expiry_timestamp", "player_groups", "expiry_timestamp"),
        "在 player_groups.expiry_timestamp 上创建索引"
    );

    if (!tablesReady) return false;
    // 兼容补列时字段已存在的情况，确认必要字段可读。
    m_db->queryChecked("SELECT description, default_value FROM permissions WHERE 1=0", {});
    m_db->queryChecked("SELECT expiry_timestamp FROM player_groups WHERE 1=0", {});
    logger.debug("存储: 表格确保完成。");
    return true;
}

// --- 权限管理 ---
/**
 * @brief 插入或更新权限。
 * @param name 权限名称。
 * @param description 权限描述。
 * @param defaultValue 权限的默认值。
 * @return 如果操作成功，则返回 true；否则返回 false。
 */
bool PermissionStorage::upsertPermission(const std::string& name, const std::string& description, bool defaultValue) {
    if (!m_db) return false;
    db::IDatabase::Transaction transaction(*m_db);
    if (!transaction) return false;
    std::string defaultValueStr = defaultValue ? "1" : "0";
    bool exists;
    try {
        exists = !m_db->queryChecked("SELECT 1 FROM permissions WHERE LOWER(name) = ?", {name}).empty();
    } catch (const std::runtime_error&) {
        return false;
    }
    if (exists) {
        return m_db->executePrepared("UPDATE permissions SET description = ?, default_value = ? WHERE LOWER(name) = ?",
                                     {description, defaultValueStr, name}) && transaction.commit();
    }
    std::string insertSql = m_db->getInsertOrIgnoreSql("permissions", "name, description, default_value", "?, ?, ?", "name");
    if (!m_db->executePrepared(insertSql, {name, description, defaultValueStr})) {
        return false;
    }
    std::string updateSql = "UPDATE permissions SET description = ?, default_value = ? WHERE name = ?;";
    return m_db->executePrepared(updateSql, {description, defaultValueStr, name}) && transaction.commit();
}

/**
 * @brief 检查权限是否存在。
 * @param name 权限名称。
 * @return 如果权限存在，则返回 true；否则返回 false。
 */
bool PermissionStorage::permissionExists(const std::string& name) {
    if (!m_db) return false;
    std::string sql = "SELECT 1 FROM permissions WHERE name = ? LIMIT 1;";
    return !m_db->queryPrepared(sql, {name}).empty();
}

/**
 * @brief 获取所有权限的名称。
 * @return 包含所有权限名称的字符串向量。
 */
std::vector<std::string> PermissionStorage::fetchAllPermissionNames() {
    if (!m_db) return {};
    std::vector<std::string> list;
    std::string         sql  = "SELECT name FROM permissions;";
    auto           rows = m_db->queryPrepared(sql, {});
    for (auto& row : rows)
        if (!row.empty()) list.push_back(row[0]);
    return list;
}

std::vector<PermissionDefinition> PermissionStorage::fetchAllPermissionDefinitions() {
    if (!m_db) return {};
    std::vector<PermissionDefinition> list;
    std::string                       sql  = "SELECT name, description, default_value FROM permissions ORDER BY name ASC;";
    auto                              rows = m_db->queryPrepared(sql, {});
    for (const auto& row : rows) {
        if (row.empty() || row[0].empty()) continue;
        PermissionDefinition def;
        def.name         = row[0];
        def.description  = row.size() >= 2 ? row[1] : "";
        def.defaultValue = false;
        if (row.size() >= 3 && !row[2].empty()) {
            try {
                def.defaultValue = (std::stoi(row[2]) != 0);
            } catch (const std::exception&) {
                def.defaultValue = false;
            }
        }
        list.push_back(std::move(def));
    }
    return list;
}

/**
 * @brief 获取所有默认权限的名称。
 * @return 包含所有默认权限名称的字符串向量。
 */
std::vector<std::string> PermissionStorage::fetchDefaultPermissionNames() {
    if (!m_db) return {};
    std::vector<std::string> list;
    std::string         sql  = "SELECT name FROM permissions WHERE default_value = 1;";
    auto           rows = m_db->queryPrepared(sql, {});
    for (const auto& row : rows)
        if (!row.empty()) list.push_back(row[0]);
    return list;
}

/**
 * @brief 获取所有权限及其默认值。
 * @return 权限名称到其默认值的映射。
 */
std::unordered_map<std::string, bool> PermissionStorage::fetchAllPermissionDefaults() {
    if (!m_db) return {};
    std::unordered_map<std::string, bool> defaults;
    std::string                      sql  = "SELECT name, default_value FROM permissions;";
    auto                        rows = m_db->queryChecked(sql, {});
    for (const auto& row : rows) {
        if (row.size() >= 2 && !row[0].empty() && !row[1].empty()) {
            try {
                bool value = std::stoi(row[1]) != 0;
                auto [it, inserted] = defaults.emplace(permissionKey(row[0]), value);
                if (!inserted) it->second = it->second && value;
            } catch (const std::exception& e) {
                ::ll::mod::NativeMod::current()->getLogger().warn(
                    "权限存储: 无法将权限 '{}' 的默认值 '{}' 转换为整数: {}",
                    row[0], row[1], e.what()
                );
            }
        }
    }
    return defaults;
}

// --- 用户组管理 ---
/**
 * @brief 创建用户组。
 * @param groupName 用户组名称。
 * @param description 用户组描述。
 * @param outGroupId 输出参数，返回创建的用户组ID。
 * @return 如果用户组创建成功，则返回 true；否则返回 false。
 */
bool PermissionStorage::createGroup(
    const std::string& groupName,
    const std::string& description,
    std::string&       outGroupId
) {
    if (!m_db) return false;
    std::string insertSql = m_db->getInsertOrIgnoreSql("permission_groups", "name, description", "?, ?", "name");
    if (!m_db->executeChanged(insertSql, {groupName, description})) return false;
    outGroupId = fetchGroupIdByName(groupName);
    return !outGroupId.empty();
}

/**
 * @brief 删除用户组。
 * @param groupId 用户组ID。
 * @return 如果用户组删除成功，则返回 true；否则返回 false。
 */
bool PermissionStorage::deleteGroup(const std::string& groupId) {
    if (!m_db) return false;
    // 外键上的 ON DELETE CASCADE 将处理相关表的清理。
    std::string sql = "DELETE FROM permission_groups WHERE id = ?;";
    return m_db->executeChanged(sql, {groupId});
}

/**
 * @brief 根据用户组名称获取用户组ID。
 * @param groupName 用户组名称。
 * @return 用户组ID，如果不存在则返回空字符串。
 */
std::string PermissionStorage::fetchGroupIdByName(const std::string& groupName) {
    if (!m_db) return "";
    std::string sql  = "SELECT id FROM permission_groups WHERE name = ? LIMIT 1;";
    auto   rows = m_db->queryPrepared(sql, {groupName});
    if (rows.empty() || rows[0].empty()) return "";
    return rows[0][0];
}

/**
 * @brief 获取所有用户组的名称。
 * @return 包含所有用户组名称的字符串向量。
 */
std::vector<std::string> PermissionStorage::fetchAllGroupNames() {
    if (!m_db) return {};
    std::vector<std::string> list;
    std::string         sql  = "SELECT name FROM permission_groups;";
    auto           rows = m_db->queryPrepared(sql, {});
    for (auto& row : rows)
        if (!row.empty()) list.push_back(row[0]);
    return list;
}

/**
 * @brief 检查用户组是否存在。
 * @param groupName 用户组名称。
 * @return 如果用户组存在，则返回 true；否则返回 false。
 */
bool PermissionStorage::groupExists(const std::string& groupName) {
    if (!m_db) return false;
    std::string sql = "SELECT 1 FROM permission_groups WHERE name = ? LIMIT 1;";
    return !m_db->queryPrepared(sql, {groupName}).empty();
}

/**
 * @brief 获取用户组的详细信息。
 * @param groupName 用户组名称。
 * @return 用户组详细信息对象。
 */
GroupDetails PermissionStorage::fetchGroupDetails(const std::string& groupName) {
    if (!m_db) return {};
    std::string sql  = "SELECT id, name, description, priority FROM permission_groups WHERE name = ? LIMIT 1;";
    auto   rows = m_db->queryPrepared(sql, {groupName});

    if (!rows.empty() && rows[0].size() >= 4) {
        try {
            int priority = std::stoi(rows[0][3]);
            return GroupDetails(rows[0][0], rows[0][1], rows[0][2], priority);
        } catch (const std::exception& e) {
            ::ll::mod::NativeMod::current()->getLogger().warn(
                "权限存储: 无法将组 '{}' 的优先级 '{}' 转换为整数: {}",
                groupName, rows[0][3], e.what()
            );
        }
    }
    return {}; // 返回无效的 GroupDetails
}

/**
 * @brief 获取用户组的优先级。
 * @param groupName 用户组名称。
 * @return 用户组优先级。
 */
int PermissionStorage::fetchGroupPriority(const std::string& groupName) {
    if (!m_db) return 0;
    std::string sql  = "SELECT priority FROM permission_groups WHERE name = ? LIMIT 1;";
    auto   rows = m_db->queryPrepared(sql, {groupName});
    if (rows.empty() || rows[0].empty()) return 0;
    try {
        return std::stoi(rows[0][0]);
    } catch (const std::exception& e) {
        ::ll::mod::NativeMod::current()->getLogger().warn(
            "权限存储: 无法将组 '{}' 的优先级 '{}' 转换为整数: {}",
            groupName, rows[0][0], e.what()
        );
        return 0;
    }
}

/**
 * @brief 更新用户组优先级。
 * @param groupName 用户组名称。
 * @param priority 新的优先级。
 * @return 如果更新成功，则返回 true；否则返回 false。
 */
bool PermissionStorage::updateGroupPriority(const std::string& groupName, int priority) {
    if (!m_db) return false;
    std::string sql = "UPDATE permission_groups SET priority = ? WHERE name = ?;";
    return m_db->executePrepared(sql, {std::to_string(priority), groupName});
}

/**
 * @brief 更新用户组描述。
 * @param groupName 用户组名称。
 * @param newDescription 新的描述。
 * @return 如果更新成功，则返回 true；否则返回 false。
 */
bool PermissionStorage::updateGroupDescription(const std::string& groupName, const std::string& newDescription) {
    if (!m_db) return false;
    std::string sql = "UPDATE permission_groups SET description = ? WHERE name = ?;";
    return m_db->executePrepared(sql, {newDescription, groupName});
}

/**
 * @brief 获取用户组描述。
 * @param groupName 用户组名称。
 * @return 用户组描述，如果不存在则返回空字符串。
 */
std::string PermissionStorage::fetchGroupDescription(const std::string& groupName) {
    if (!m_db) return "";
    std::string sql  = "SELECT description FROM permission_groups WHERE name = ? LIMIT 1;";
    auto   rows = m_db->queryPrepared(sql, {groupName});
    if (rows.empty() || rows[0].empty()) return "";
    return rows[0][0];
}

// --- 用户组权限管理 ---
/**
 * @brief 为用户组添加权限规则。
 * @param groupId 用户组ID。
 * @param permissionRule 权限规则。
 * @return 如果添加成功，则返回 true；否则返回 false。
 */
PermissionResult PermissionStorage::changeRule(const std::string& groupId, const std::string& rule, bool adding) {
    using R = PermissionResult;
    db::IDatabase::Transaction transaction(*m_db);
    if (!transaction) return R::DatabaseError;
    const auto opposite = rule.starts_with('-') ? rule.substr(1) : "-" + rule;
    bool exists = false, conflict = false;
    try {
        for (auto& row : m_db->queryChecked(
                 "SELECT permission_rule FROM group_permissions WHERE group_id = ? AND LOWER(permission_rule) IN (?, ?)",
                 {groupId, rule, opposite})) {
            auto key = permissionKey(row[0]);
            exists |= key == rule;
            conflict |= key == opposite;
        }
    } catch (const std::exception&) {
        return R::DatabaseError;
    }
    if (adding && exists && !conflict) return R::RuleAlreadyExists;
    if (!adding && !exists) return R::RuleNotFound;
    if (!m_db->executePrepared(
            "DELETE FROM group_permissions WHERE group_id = ? AND LOWER(permission_rule) = ?",
            {groupId, adding ? opposite : rule})) return R::DatabaseError;
    if (adding && !exists && !addPermissionToGroup(groupId, rule)) return R::DatabaseError;
    return transaction.commit() ? R::Success : R::DatabaseError;
}

bool PermissionStorage::addPermissionToGroup(const std::string& groupId, const std::string& permissionRule) {
    if (!m_db) return false;
    std::string insertSql = m_db->getInsertOrIgnoreSql(
        "group_permissions",
        "group_id, permission_rule",
        "?, ?",
        "group_id, permission_rule"
    );
    return m_db->executeChanged(insertSql, {groupId, permissionRule});
}

/**
 * @brief 从用户组中移除权限规则。
 * @param groupId 用户组ID。
 * @param permissionRule 权限规则。
 * @return 如果移除成功，则返回 true；否则返回 false。
 */
bool PermissionStorage::removePermissionFromGroup(const std::string& groupId, const std::string& permissionRule) {
    if (!m_db) return false;
    std::string sql = "DELETE FROM group_permissions WHERE group_id = ? AND permission_rule = ?;";
    return m_db->executeChanged(sql, {groupId, permissionRule});
}

/**
 * @brief 获取用户组的直接权限。
 * @param groupId 用户组ID。
 * @return 包含用户组直接权限规则的字符串向量。
 */
std::vector<std::string> PermissionStorage::fetchDirectPermissionsOfGroup(const std::string& groupId) {
    if (!m_db) return {};
    std::vector<std::string> perms;
    std::string         sql  = "SELECT permission_rule FROM group_permissions WHERE group_id = ?;";
    auto           rows = m_db->queryPrepared(sql, {groupId});
    for (auto& row : rows)
        if (!row.empty()) perms.push_back(row[0]);
    return perms;
}

/**
 * @brief 批量获取用户组的直接权限。
 * @param groupIds 用户组ID向量。
 * @return 用户组ID到其直接权限规则向量的映射。
 */
std::unordered_map<std::string, std::vector<std::string>>
PermissionStorage::fetchDirectPermissionsOfGroups(const std::vector<std::string>& groupIds) {
    if (!m_db) return {};
    return m_db->fetchDirectPermissionsOfGroups(groupIds);
}

// --- 继承关系管理 ---
/**
 * @brief 添加用户组继承关系。
 * @param groupId 子用户组ID。
 * @param parentGroupId 父用户组ID。
 * @return 如果添加成功，则返回 true；否则返回 false。
 */
bool PermissionStorage::addGroupInheritance(const std::string& groupId, const std::string& parentGroupId) {
    if (!m_db) return false;
    std::string insertSql = m_db->getInsertOrIgnoreSql(
        "group_inheritance",
        "group_id, parent_group_id",
        "?, ?",
        "group_id, parent_group_id"
    );
    return m_db->executeChanged(insertSql, {groupId, parentGroupId});
}

/**
 * @brief 移除用户组继承关系。
 * @param groupId 子用户组ID。
 * @param parentGroupId 父用户组ID。
 * @return 如果移除成功，则返回 true；否则返回 false。
 */
bool PermissionStorage::removeGroupInheritance(const std::string& groupId, const std::string& parentGroupId) {
    if (!m_db) return false;
    std::string sql = "DELETE FROM group_inheritance WHERE group_id = ? AND parent_group_id = ?;";
    return m_db->executeChanged(sql, {groupId, parentGroupId});
}

/**
 * @brief 获取所有继承关系。
 * @return 父用户组ID到其子用户组ID集合的映射。
 */
std::unordered_map<std::string, std::set<std::string>> PermissionStorage::fetchAllInheritance() {
    if (!m_db) return {};
    std::unordered_map<std::string, std::set<std::string>> parentToChildren;
    std::string                             sql  = "SELECT T1.name AS child_name, T2.name AS parent_name "
                                              "FROM group_inheritance gi "
                                              "JOIN permission_groups T1 ON gi.group_id = T1.id "
                                              "JOIN permission_groups T2 ON gi.parent_group_id = T2.id;";
    auto                               rows = m_db->queryChecked(sql, {});
    for (const auto& row : rows) {
        if (row.size() >= 2 && !row[0].empty() && !row[1].empty()) {
            parentToChildren[row[1]].insert(row[0]); // parent -> set<child>
        }
    }
    return parentToChildren;
}


// --- 玩家用户组管理 ---
/**
 * @brief 将玩家添加到用户组。
 * @param playerUuid 玩家UUID。
 * @param groupId 用户组ID。
 * @return 如果添加成功，则返回 true；否则返回 false。
 */
bool PermissionStorage::addPlayerToGroup(const std::string& playerUuid, const std::string& groupId) {
    return addPlayerToGroup(playerUuid, groupId, std::nullopt);
}

bool PermissionStorage::addPlayerToGroup(
    const std::string&              playerUuid,
    const std::string&              groupId,
    const std::optional<long long>& expiryTimestamp
) {
    if (!m_db) return false;

    std::optional<std::string> expiry;
    if (expiryTimestamp) expiry = std::to_string(*expiryTimestamp);

    const std::string insertSql =
        "INSERT INTO player_groups (player_uuid, group_id, expiry_timestamp) VALUES (?, ?, ?) ";
    if (m_db->getType() == db::DatabaseType::MySQL) {
        return m_db->executePrepared(
            insertSql + "ON DUPLICATE KEY UPDATE expiry_timestamp = ?;",
            {playerUuid, groupId, expiry, expiry}
        );
    }
    return m_db->executePrepared(
        insertSql + "ON CONFLICT (player_uuid, group_id) DO UPDATE SET expiry_timestamp = excluded.expiry_timestamp;",
        {playerUuid, groupId, expiry}
    );
}

/**
 * @brief 将玩家从用户组中移除。
 * @param playerUuid 玩家UUID。
 * @param groupId 用户组ID。
 * @return 如果移除成功，则返回 true；否则返回 false。
 */
bool PermissionStorage::removePlayerFromGroup(const std::string& playerUuid, const std::string& groupId) {
    if (!m_db) return false;
    std::string sql = "DELETE FROM player_groups WHERE player_uuid = ? AND group_id = ?;";
    return m_db->executeChanged(sql, {playerUuid, groupId});
}

/**
 * @brief 获取玩家所属的用户组及其详细信息。
 * @param playerUuid 玩家UUID。
 * @return 包含玩家所属用户组详细信息的向量。
 */
std::vector<GroupDetails> PermissionStorage::fetchPlayerGroupsWithDetails(const std::string& playerUuid) {
    if (!m_db) return {};
    std::vector<GroupDetails> playerGroupDetails;

    long long currentTime =
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();

    // 修改SQL查询以选择 expiry_timestamp 并过滤过期的记录
    std::string sql =
        "SELECT pg.id, pg.name, pg.description, pg.priority, pgr.expiry_timestamp " // <-- 添加 pgr.expiry_timestamp
        "FROM permission_groups pg "
        "JOIN player_groups pgr ON pg.id = pgr.group_id "
        "WHERE pgr.player_uuid = ? AND (pgr.expiry_timestamp IS NULL OR pgr.expiry_timestamp > ?);";

    auto rows = m_db->queryPrepared(sql, {playerUuid, std::to_string(currentTime)});
    for (const auto& row : rows) {
        if (row.size() >= 5) { // <-- 检查5列
            try {
                int                      priority = std::stoi(row[3]);
                std::optional<long long> expirationTime;
                if (!row[4].empty()) { // 检查 expiry_timestamp 是否为 NULL
                    expirationTime = std::stoll(row[4]);
                }
                playerGroupDetails.emplace_back(row[0], row[1], row[2], priority, expirationTime);
            } catch (const std::exception& e) {
                ::ll::mod::NativeMod::current()->getLogger().warn(
                    "权限存储: 无法解析玩家组 '{}' 的详细信息: {}",
                    row[1],
                    e.what()
                );
            }
        }
    }
    return playerGroupDetails;
}

/**
 * @brief 获取指定用户组中的所有玩家UUID。
 * @param groupId 用户组ID。
 * @return 包含玩家UUID的字符串向量。
 */
std::vector<std::string> PermissionStorage::fetchPlayersInGroup(const std::string& groupId) {
    if (!m_db) return {};
    std::vector<std::string> players;
    auto now = std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now()).time_since_epoch().count();
    auto rows = m_db->queryPrepared(
        "SELECT player_uuid FROM player_groups WHERE group_id = ? AND (expiry_timestamp IS NULL OR expiry_timestamp > ?)",
        {groupId, std::to_string(now)}
    );
    for (auto& row : rows)
        if (!row.empty()) players.push_back(row[0]);
    return players;
}

/**
 * @brief 获取在多个用户组中的所有玩家UUID。
 * @param groupIds 用户组ID向量。
 * @return 包含玩家UUID的字符串向量。
 */
std::vector<std::string> PermissionStorage::fetchPlayersInGroups(const std::vector<std::string>& groupIds) {
    if (!m_db || groupIds.empty()) return {};
    std::vector<std::string> players;
    std::string         placeholders = m_db->getInClausePlaceholders(groupIds.size());
    std::string         sql          = "SELECT DISTINCT player_uuid FROM player_groups WHERE group_id IN (" + placeholders + ");";
    auto           rows         = m_db->queryPrepared(sql, db::SqlParams(groupIds.begin(), groupIds.end()));
    for (auto& row : rows)
        if (!row.empty()) players.push_back(row[0]);
    return players;
}

/**
 * @brief 根据用户组名称获取用户组ID。
 * @param groupNames 用户组名称集合。
 * @return 用户组名称到用户组ID的映射。
 */
std::unordered_map<std::string, std::string> PermissionStorage::fetchGroupIdsByNames(const std::set<std::string>& groupNames) {
    if (!m_db || groupNames.empty()) return {};
    std::unordered_map<std::string, std::string> groupNameMap;
    db::SqlParams                          namesVec(groupNames.begin(), groupNames.end());
    std::string                        placeholders = m_db->getInClausePlaceholders(namesVec.size());
    std::string                        sql          = "SELECT name, id FROM permission_groups WHERE name IN (" + placeholders + ");";
    auto                          rows         = m_db->queryPrepared(sql, namesVec);
    for (const auto& row : rows) {
        if (row.size() >= 2 && !row[0].empty() && !row[1].empty()) {
            groupNameMap[row[0]] = row[1];
        }
    }
    return groupNameMap;
}

/**
 * @brief 根据用户组名称获取用户组详细信息。
 * @param groupNames 用户组名称集合。
 * @return 用户组名称到用户组详细信息的映射。
 */
std::unordered_map<std::string, GroupDetails> PermissionStorage::fetchGroupDetailsByNames(const std::set<std::string>& groupNames) {
    if (!m_db || groupNames.empty()) return {};
    std::unordered_map<std::string, GroupDetails> groupDetailsMap;
    db::SqlParams                           namesVec(groupNames.begin(), groupNames.end());
    std::string                         placeholders = m_db->getInClausePlaceholders(namesVec.size());
    std::string                         sql          = "SELECT id, name, description, priority FROM permission_groups WHERE name IN (" + placeholders + ");";
    auto                           rows         = m_db->queryPrepared(sql, namesVec);

    for (const auto& row : rows) {
        if (row.size() >= 4 && !row[0].empty() && !row[1].empty() && !row[3].empty()) {
            try {
                int priority = std::stoi(row[3]);
                groupDetailsMap[row[1]] = GroupDetails(row[0], row[1], row[2], priority);
            } catch (const std::exception& e) {
                ::ll::mod::NativeMod::current()->getLogger().warn(
                    "权限存储: 无法将组 '{}' 的优先级 '{}' 转换为整数: {}",
                    row[1], row[3], e.what()
                );
            }
        }
    }
    return groupDetailsMap;
}

// --- 批量操作 ---
/**
 * @brief 为用户组批量添加权限规则。
 * @param groupId 用户组ID。
 * @param permissionRules 权限规则向量。
 * @return 成功添加的权限数量。
 */
size_t
PermissionStorage::addPermissionsToGroup(const std::string& groupId, const std::vector<std::string>& permissionRules) {
    if (!m_db || permissionRules.empty()) return 0;
    db::IDatabase::Transaction transaction(*m_db);
    if (!transaction) return 0;

    size_t successCount = 0;
    std::string insertSql    = m_db->getInsertOrIgnoreSql(
        "group_permissions",
        "group_id, permission_rule",
        "?, ?",
        "group_id, permission_rule"
    );

    for (const auto& rule : permissionRules) {
        if (rule.empty() || rule == "-") continue;
        if (m_db->executePrepared(insertSql, {groupId, rule})) {
            successCount++;
        }
    }

    if (!transaction.commit()) return 0;
    return successCount;
}

/**
 * @brief 从用户组中批量移除权限规则。
 * @param groupId 用户组ID。
 * @param permissionRules 权限规则向量。
 * @return 成功移除的权限数量。
 */
size_t PermissionStorage::removePermissionsFromGroup(
    const std::string&              groupId,
    const std::vector<std::string>& permissionRules
) {
    if (!m_db || permissionRules.empty()) return 0;
    db::IDatabase::Transaction transaction(*m_db);
    if (!transaction) return 0;

    size_t successCount = 0;
    std::string deleteSql    = "DELETE FROM group_permissions WHERE group_id = ? AND permission_rule = ?;";

    for (const auto& rule : permissionRules) {
        if (rule.empty() || rule == "-") continue;
        if (m_db->executePrepared(deleteSql, {groupId, rule})) {
            successCount++;
        }
    }

    if (!transaction.commit()) return 0;
    return successCount;
}

std::vector<MembershipChange> PermissionStorage::changeMemberships(
    const std::vector<MembershipChange>& changes, bool adding
) {
    std::vector<MembershipChange> committed;
    if (changes.empty()) return committed;
    db::IDatabase::Transaction transaction(*m_db);
    if (!transaction) return {};
    auto sql = adding ? m_db->getInsertOrIgnoreSql(
        "player_groups", "player_uuid, group_id, expiry_timestamp", "?, ?, ?", "player_uuid, group_id"
    ) : "DELETE FROM player_groups WHERE player_uuid = ? AND group_id = ?;";
    for (const auto& change : changes) {
        db::SqlParams params{change.playerUuid, change.groupId};
        if (adding) {
            params.push_back(change.expiry ? std::optional(std::to_string(*change.expiry)) : std::nullopt);
        }
        if (m_db->executeChanged(sql, params)) committed.push_back(change);
    }
    if (!transaction.commit()) return {};
    return committed;
}

/**
 * @brief 获取用户组的所有直接父用户组ID。
 * @param groupId 用户组ID。
 * @return 包含直接父用户组ID的字符串向量。
 */
std::vector<std::string> PermissionStorage::fetchDirectParentGroupIds(const std::string& groupId) {
    if (!m_db) return {};
    std::vector<std::string> parentIds;
    std::string         sql  = "SELECT parent_group_id FROM group_inheritance WHERE group_id = ?;";
    auto           rows = m_db->queryPrepared(sql, {groupId});
    for (auto& row : rows)
        if (!row.empty()) parentIds.push_back(row[0]);
    return parentIds;
}

/**
 * @brief 根据用户组ID获取用户组名称。
 * @param groupIds 用户组ID向量。
 * @return 用户组ID到用户组名称的映射。
 */
std::unordered_map<std::string, std::string> PermissionStorage::fetchGroupNamesByIds(const std::vector<std::string>& groupIds) {
    if (!m_db || groupIds.empty()) return {};
    std::unordered_map<std::string, std::string> groupNameMap;
    std::string                        placeholders = m_db->getInClausePlaceholders(groupIds.size());
    std::string                        sql          = "SELECT id, name FROM permission_groups WHERE id IN (" + placeholders + ");";
    auto                          rows         = m_db->queryPrepared(sql, db::SqlParams(groupIds.begin(), groupIds.end()));
    for (const auto& row : rows) {
        if (row.size() >= 2 && !row[0].empty() && !row[1].empty()) {
            groupNameMap[row[0]] = row[1];
        }
    }
    return groupNameMap;
}

std::vector<std::pair<std::string, std::string>> PermissionStorage::fetchExpiredMemberships(long long cutoff) {
    auto rows = m_db->queryPrepared(
        "SELECT p.player_uuid, g.name FROM player_groups p JOIN permission_groups g ON g.id = p.group_id "
        "WHERE p.expiry_timestamp <= ?", {std::to_string(cutoff)}
    );
    std::vector<std::pair<std::string, std::string>> memberships;
    for (const auto& row : rows) memberships.emplace_back(row[0], row[1]);
    return memberships;
}

bool PermissionStorage::removeExpiredMembership(
    const std::string& playerUuid, const std::string& groupId, long long cutoff
) {
    return m_db->executeChanged(
        "DELETE FROM player_groups WHERE player_uuid = ? AND group_id = ? AND expiry_timestamp <= ?",
        {playerUuid, groupId, std::to_string(cutoff)}
    );
}

/**
 * @brief 获取玩家在特定用户组中的过期时间戳。
 * @param playerUuid 玩家UUID。
 * @param groupId 用户组ID。
 * @return 如果存在且有过期时间，则返回过期时间戳；如果永不过期或不存在，则返回 std::nullopt。
 */
std::optional<long long>
PermissionStorage::fetchPlayerGroupExpirationTime(const std::string& playerUuid, const std::string& groupId) {
    if (!m_db) return std::nullopt;
    std::string sql  = "SELECT expiry_timestamp FROM player_groups WHERE player_uuid = ? AND group_id = ? LIMIT 1;";
    auto        rows = m_db->queryPrepared(sql, {playerUuid, groupId});

    if (rows.empty() || rows[0].empty()) {
        // 玩家不在组中
        return std::nullopt;
    }
    if (rows[0][0].empty()) {
        // 在组中，但永不过期 (NULL)
        return std::nullopt;
    }

    try {
        return std::stoll(rows[0][0]); // 返回时间戳
    } catch (const std::exception& e) {
        ::ll::mod::NativeMod::current()->getLogger().error(
            "权限存储: 无法将玩家 '{}' 组ID '{}' 的过期时间 '{}' 转换为 long long: {}",
            playerUuid,
            groupId,
            rows[0][0],
            e.what()
        );
        return std::nullopt; // 错误情况
    }
}
PermissionResult PermissionStorage::changeExpiry(
    const std::string& uuid, const std::string& groupId, ExpiryAction action, long long seconds
) {
    using R = PermissionResult;
    if (seconds < 0 || (action != ExpiryAction::Set && !seconds)) return R::InvalidDuration;
    db::IDatabase::Transaction transaction(*m_db);
    if (!transaction) return R::DatabaseError;
    try {
        auto sql = std::string("SELECT expiry_timestamp FROM player_groups WHERE player_uuid = ? AND group_id = ?");
        if (m_db->getType() != db::DatabaseType::SQLite) sql += " FOR UPDATE";
        auto rows = m_db->queryChecked(sql, {uuid, groupId});
        if (rows.empty()) return R::PlayerNotInGroup;
        auto now = std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now()).time_since_epoch().count();
        const bool permanent = rows[0][0].empty();
        const long long old = permanent ? 0 : std::stoll(rows[0][0]);
        if (!permanent && old <= now) return R::PlayerNotInGroup;
        if (action != ExpiryAction::Set && permanent) return R::PermanentMember;
        long long base = action == ExpiryAction::Set ? now : old;
        if (action == ExpiryAction::Reduce) {
            if (seconds >= old - now) return R::InvalidDuration;
            seconds = -seconds;
        } else if (seconds > std::numeric_limits<long long>::max() - base) return R::InvalidDuration;
        long long next = seconds ? base + seconds : 0;
        if (next == old) return R::NoChange;
        std::optional<std::string> expiry;
        if (next) expiry = std::to_string(next);
        if (!m_db->executeChanged("UPDATE player_groups SET expiry_timestamp = ? WHERE player_uuid = ? AND group_id = ?",
                                  {expiry, uuid, groupId})) return R::DatabaseError;
        return transaction.commit() ? R::Success : R::DatabaseError;
    } catch (const std::exception&) {
        return R::DatabaseError;
    }
}
} // namespace internal
} // namespace permission
} // namespace BA
