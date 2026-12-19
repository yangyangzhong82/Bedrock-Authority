(() => {
    const TOKEN_KEY = "ba_web_token";

    const VIEW_META = {
        groups: {
            title: "权限组管理",
            desc: "按角色组织服务器权限，支持继承、优先级覆盖和临时成员授权。",
        },
        players: {
            title: "玩家权限",
            desc: "按玩家名或 UUID 查看与分配权限组，直观查看每位玩家的生效规则。",
        },
        permissions: {
            title: "权限节点库",
            desc: "集中浏览已注册的权限节点与默认值，并一键授予或拒绝给指定权限组。",
        },
        check: {
            title: "权限检测",
            desc: "模拟服务器实时判定，直接查看玩家是否拥有某项权限以及命中了哪条规则。",
        },
    };

    const state = {
        token: localStorage.getItem(TOKEN_KEY) || "",
        authRequired: false,
        view: "groups",
        overview: null,
        groups: [],
        permissions: [],
        permissionMap: new Map(),
        players: [],
        selectedGroupName: null,
        selectedGroupDetail: null,
        selectedGroupTab: "permissions",
        ruleMode: "allow",
        selectedPlayerUuid: null,
        selectedPlayerDetail: null,
        expiryTarget: null,
    };

    const $ = (id) => document.getElementById(id);

    function escapeHtml(value) {
        return String(value ?? "")
            .replace(/&/g, "&amp;")
            .replace(/</g, "&lt;")
            .replace(/>/g, "&gt;")
            .replace(/"/g, "&quot;")
            .replace(/'/g, "&#39;");
    }

    function showToast(message, type = "info") {
        const container = $("toastContainer");
        const el = document.createElement("div");
        el.className = `toast ${type}`;
        el.textContent = message;
        container.appendChild(el);
        setTimeout(() => {
            el.style.opacity = "0";
            el.style.transition = "opacity 0.2s ease";
            setTimeout(() => el.remove(), 220);
        }, 3000);
    }

    function formatRemaining(seconds) {
        if (seconds === null || seconds === undefined) return "永久";
        if (seconds <= 0) return "即将过期";
        const days = Math.floor(seconds / 86400);
        const hours = Math.floor((seconds % 86400) / 3600);
        const mins = Math.floor((seconds % 3600) / 60);
        if (days > 0) return `剩余 ${days}天${hours > 0 ? hours + "小时" : ""}`;
        if (hours > 0) return `剩余 ${hours}小时${mins > 0 ? mins + "分" : ""}`;
        if (mins > 0) return `剩余 ${mins}分钟`;
        return `剩余 ${seconds}秒`;
    }

    function formatTimestamp(ts) {
        if (!ts) return "永不过期";
        const d = new Date(ts * 1000);
        return d.toLocaleString("zh-CN", { hour12: false });
    }

    function setServerOnline(online) {
        const dot = $("serverStatusDot");
        const text = $("serverStatusText");
        dot.classList.toggle("offline", !online);
        text.textContent = online ? "已连接服务器" : "连接已断开";
    }

    async function api(path, options = {}) {
        const headers = Object.assign({ "Content-Type": "application/json" }, options.headers || {});
        if (state.token) {
            headers["X-BA-Token"] = state.token;
        }
        let resp;
        try {
            resp = await fetch(path, {
                method: options.method || "GET",
                headers,
                body: options.body !== undefined ? JSON.stringify(options.body) : undefined,
            });
        } catch (err) {
            setServerOnline(false);
            throw new Error("无法连接到服务器，请确认服务端正在运行");
        }

        setServerOnline(true);
        let data = {};
        try {
            data = await resp.json();
        } catch {
            data = {};
        }

        if (resp.status === 401 && path !== "/api/auth/status") {
            openAuthOverlay("令牌无效或已过期，请重新输入");
            throw new Error(data.error || "需要访问令牌");
        }
        if (!resp.ok) {
            throw new Error(data.error || `请求失败 (${resp.status})`);
        }
        return data;
    }

    function openModal(id) {
        $(id).classList.remove("hidden");
    }

    function closeModal(id) {
        $(id).classList.add("hidden");
    }

    function openAuthOverlay(errorMsg = "") {
        const err = $("authErrorText");
        if (errorMsg) {
            err.textContent = errorMsg;
            err.classList.remove("hidden");
        } else {
            err.classList.add("hidden");
        }
        openModal("authOverlay");
        setTimeout(() => $("authTokenInput").focus(), 30);
    }

    function computeDurationSeconds(presetValue, customHoursValue) {
        if (presetValue !== "custom") {
            return Number(presetValue) || 0;
        }
        const raw = customHoursValue.trim();
        const units = { w: 604800, d: 86400, h: 3600, m: 60, s: 1 };
        let total = 0;
        if (/^(?:\d+\.?\d*|\.\d+)$/.test(raw)) total = Number(raw) * 3600;
        else {
            const parts = /(\d+\.?\d*|\.\d+)([wdhms])/y;
            while (parts.lastIndex < raw.length) {
                const part = parts.exec(raw);
                if (!part) throw new Error("请填写小时数或 1d12h30m 等时长");
                total += Number(part[1]) * units[part[2]];
            }
        }
        const seconds = Math.floor(total);
        if (!Number.isSafeInteger(seconds) || seconds < 1) throw new Error("时长至少一秒且不能超出范围");
        return seconds;
    }

    function bindDurationToggle(presetId, wrapId) {
        const preset = $(presetId);
        const wrap = $(wrapId);
        const sync = () => wrap.classList.toggle("hidden", preset.value !== "custom");
        preset.addEventListener("change", sync);
        sync();
    }

    /* ---------------- 数据加载 ---------------- */

    async function checkAuthAndBoot() {
        try {
            const status = await api("/api/auth/status");
            state.authRequired = !!status.authRequired;
            $("logoutBtn").classList.toggle("hidden", !state.authRequired);
            if (state.authRequired && !status.authorized) {
                openAuthOverlay();
                return;
            }
            closeModal("authOverlay");
            await refreshAll();
        } catch (err) {
            showToast(err.message, "error");
        }
    }

    async function refreshAll() {
        try {
            const [overview, permsData, playersData] = await Promise.all([
                api("/api/overview"),
                api("/api/permissions"),
                api("/api/players"),
            ]);

            state.overview = overview;
            state.groups = overview.groups || [];
            state.permissions = permsData.permissions || [];
            state.permissionMap = new Map(state.permissions.map((p) => [p.name.toLowerCase(), p]));
            state.players = playersData.players || [];

            renderSummary();
            updateDatalists();
            renderGroupList();
            renderPlayerList();
            renderPermissionCatalog();

            // 同步当前选中的权限组详情
            if (state.selectedGroupName && state.groups.some((g) => g.name === state.selectedGroupName)) {
                await loadGroupDetail(state.selectedGroupName, false);
            } else if (state.groups.length > 0) {
                await loadGroupDetail(state.groups[0].name, false);
            } else {
                state.selectedGroupName = null;
                state.selectedGroupDetail = null;
                renderGroupDetail();
            }

            // 同步当前选中的玩家详情
            if (state.selectedPlayerUuid) {
                await loadPlayerDetail(state.selectedPlayerUuid, false);
            }
        } catch (err) {
            showToast(err.message, "error");
        }
    }

    function renderSummary() {
        const stats = state.overview?.stats || {};
        $("navGroupCount").textContent = stats.groupCount ?? 0;
        $("navPlayerCount").textContent = stats.knownPlayerCount ?? 0;
        $("navPermCount").textContent = stats.permissionCount ?? 0;
        $("statOnline").textContent = stats.onlinePlayerCount ?? 0;
        $("statGroups").textContent = stats.groupCount ?? 0;
        $("statPerms").textContent = stats.permissionCount ?? 0;
        $("sidebarDbType").textContent = (state.overview?.dbType || "-").toUpperCase();
        $("sidebarDefaultGroup").textContent = state.overview?.defaultGroup || "已禁用";
    }

    function updateDatalists() {
        const nodeList = $("registeredNodeDatalist");
        nodeList.innerHTML = state.permissions
            .map((p) => `<option value="${escapeHtml(p.name)}">${escapeHtml(p.description || "")}</option>`)
            .join("");

        const playerList = $("knownPlayerDatalist");
        playerList.innerHTML = state.players
            .map((p) => {
                const label = p.name ? `${p.name} (${p.online ? "在线" : "离线"})` : p.uuid;
                return `<option value="${escapeHtml(p.name || p.uuid)}">${escapeHtml(label)}</option>`;
            })
            .join("");

        const prevTarget = $("permGroupTargetSelect").value;
        const targetSelect = $("permGroupTargetSelect");
        if (state.groups.length === 0) {
            targetSelect.innerHTML = `<option value="">暂无权限组</option>`;
        } else {
            targetSelect.innerHTML = state.groups
                .map((g) => `<option value="${escapeHtml(g.name)}">快捷授权目标：${escapeHtml(g.name)}</option>`)
                .join("");
            if (prevTarget && state.groups.some((g) => g.name === prevTarget)) {
                targetSelect.value = prevTarget;
            } else if (state.selectedGroupName && state.groups.some((g) => g.name === state.selectedGroupName)) {
                targetSelect.value = state.selectedGroupName;
            }
        }
    }

    /* ---------------- 视图切换 ---------------- */

    function switchView(viewName) {
        state.view = viewName;
        document.querySelectorAll(".nav-item").forEach((btn) => {
            btn.classList.toggle("active", btn.dataset.view === viewName);
        });
        document.querySelectorAll(".view").forEach((sec) => {
            sec.classList.toggle("active", sec.id === `view-${viewName}`);
        });
        const meta = VIEW_META[viewName] || VIEW_META.groups;
        $("pageTitle").textContent = meta.title;
        $("pageDesc").textContent = meta.desc;
    }

    /* ---------------- 视图 1：权限组 ---------------- */

    function renderGroupList() {
        const container = $("groupList");
        const keyword = $("groupSearchInput").value.trim().toLowerCase();
        const filtered = state.groups.filter((g) => {
            if (!keyword) return true;
            return (
                g.name.toLowerCase().includes(keyword) ||
                (g.description || "").toLowerCase().includes(keyword)
            );
        });

        if (filtered.length === 0) {
            container.innerHTML = `<div class="empty-inline">${
                state.groups.length === 0 ? "还没有权限组，点击右上角创建一个吧。" : "没有匹配的权限组"
            }</div>`;
            return;
        }

        container.innerHTML = filtered
            .map((g) => {
                const selected = g.name === state.selectedGroupName ? "selected" : "";
                const defaultBadge = g.isDefault ? `<span class="badge badge-default">默认组</span>` : "";
                const parentText =
                    g.directParents && g.directParents.length > 0
                        ? `继承 ${g.directParents.join(", ")}`
                        : "无继承";
                return `
                    <button type="button" class="list-card ${selected}" data-select-group="${escapeHtml(g.name)}">
                        <div class="list-card-top">
                            <span class="list-card-title">${escapeHtml(g.name)}</span>
                            <span class="badge badge-priority">优先级 ${g.priority}</span>
                        </div>
                        <div class="list-card-desc">${escapeHtml(g.description || "暂无描述")}</div>
                        <div class="list-card-meta">
                            ${defaultBadge}
                            <span>规则 ${g.directPermCount}</span>
                            <span>·</span>
                            <span>成员 ${g.memberCount}</span>
                            <span>·</span>
                            <span>${escapeHtml(parentText)}</span>
                        </div>
                    </button>
                `;
            })
            .join("");
    }

    async function loadGroupDetail(groupName, showError = true) {
        state.selectedGroupName = groupName;
        renderGroupList();
        try {
            state.selectedGroupDetail = await api(`/api/groups/${encodeURIComponent(groupName)}`);
            renderGroupDetail();
        } catch (err) {
            if (showError) showToast(err.message, "error");
        }
    }

    function renderGroupDetail() {
        const detail = state.selectedGroupDetail;
        const empty = $("groupEmptyState");
        const content = $("groupDetailContent");
        if (!detail) {
            empty.classList.remove("hidden");
            content.classList.add("hidden");
            return;
        }
        empty.classList.add("hidden");
        content.classList.remove("hidden");

        $("detailGroupName").textContent = detail.name;
        $("detailGroupDesc").textContent = detail.description || "暂无描述（可在“基础设置”中补充）";
        $("detailGroupPriorityBadge").textContent = `优先级 ${detail.priority}`;
        $("detailGroupDefaultBadge").classList.toggle("hidden", !detail.isDefault);
        $("toggleDefaultGroupBtn").textContent = detail.isDefault ? "取消默认组" : "设为默认组";

        $("defaultModeSection").classList.toggle("hidden", !detail.isDefault);
        $("defaultModeSelect").value = state.overview.defaultGroupMode || "fallback";
        $("editGroupDesc").value = detail.description || "";
        $("editGroupPriority").value = detail.priority ?? 0;

        renderGroupRules(detail);
        renderGroupMembers(detail);
        renderGroupInheritance(detail);
    }

    // 目录只用于浏览，授权、移除始终使用叶子的完整节点名。
    function renderNodeTree(id, items, keyword, empty, scope) {
        const container = $(id);
        const catalog = id === "permCatalogContainer";
        const direct = id === "directRulesList";
        const player = id === "playerEffectivePermsList";
        const query = keyword.trim().toLowerCase();
        if (container.dataset.scope !== scope) {
            container.dataset.scope = scope;
            container.savedBranches = new Set();
        } else if (!container.dataset.search) {
            container.savedBranches = new Set(Array.from(container.querySelectorAll("details[open]"), d => d.dataset.branch));
        }
        container.dataset.search = query;
        const root = { children: new Map(), leaves: [], count: 0 };
        for (const item of items) {
            const name = item.pattern ?? item.name;
            const allow = item.state ?? item.defaultValue;
            const desc = item.description || state.permissionMap.get(name.toLowerCase())?.description || "";
            const rule = (allow ? "" : "-") + name;
            if (query && !rule.toLowerCase().includes(query) && !desc.toLowerCase().includes(query)) continue;
            const parts = name.split(".");
            let branch = root;
            branch.count++;
            for (const part of parts.slice(0, -1)) {
                const key = part.toLowerCase();
                if (!branch.children.has(key)) {
                    branch.children.set(key, { label: part, children: new Map(), leaves: [], count: 0, denied: 0 });
                }
                branch = branch.children.get(key);
                branch.count++;
                if (!allow) branch.denied++;
            }
            branch.leaves.push({ name, allow, desc, rule });
        }
        if (!root.count) {
            container.innerHTML = `<div class="empty-inline">${items.length ? "没有匹配的节点或描述" : empty}</div>`;
            return;
        }
        const leaf = ({ name, allow, desc, rule }) => {
            const node = escapeHtml(name);
            let actions = "";
            if (direct) {
                actions = `<button type="button" class="btn btn-danger-ghost btn-xs" data-remove-rule="${escapeHtml(rule)}">移除</button>`;
            } else if (catalog && state.groups.length) {
                actions = `<button type="button" class="btn btn-allow-soft btn-xs" data-quick-rule="${node}">授予</button>
                    <button type="button" class="btn btn-deny-soft btn-xs" data-quick-rule="-${node}">拒绝</button>`;
            } else if (player && !name.includes("*")) {
                actions = `<button type="button" class="btn btn-subtle btn-xs" data-trace="${node}">查看来源</button>`;
            }
            return `<div class="tree-leaf">
                <span class="rule-state-tag ${allow ? "allow" : "deny"}">${catalog ? "默认" : ""}${allow ? "允许" : "拒绝"}</span>
                <div class="tree-node"><code>${node}</code>${desc ? `<small>${escapeHtml(desc)}</small>` : ""}</div>
                <div class="catalog-actions">${actions}</div></div>`;
        };
        const draw = (branch, prefix) => {
            const rows = branch.leaves.sort((a, b) => a.name.localeCompare(b.name)).map(leaf).join("");
            const folders = Array.from(branch.children.entries()).sort(([a], [b]) => a.localeCompare(b));
            return rows + folders.map(([key, child]) => {
                const path = prefix + key + ".";
                const open = query || container.savedBranches.has(path);
                return `<details data-branch="${escapeHtml(path)}" ${open ? "open" : ""}>
                    <summary><code>${escapeHtml(child.label || "(空段)")}</code>
                        <span class="count-pill">${child.count}</span>
                        ${!catalog && child.denied ? `<small>拒绝 ${child.denied}</small>` : ""}
                    </summary><div class="tree-children">${draw(child, path)}</div>
                </details>`;
            }).join("");
        };
        container.innerHTML = `<div class="tree-toolbar">
            <span>${query ? "匹配 " : ""}${root.count} 个节点</span>
            ${root.children.size ? `<button class="btn btn-subtle btn-xs" type="button" data-expand="yes">全部展开</button>
            <button class="btn btn-subtle btn-xs" type="button" data-expand="no">全部收起</button>` : ""}
            </div><div class="tree-body">${draw(root, "")}</div>`;
    }

    function renderGroupRules(detail) {
        const direct = (detail.directPermissions || []).map(rule => ({
            pattern: rule.startsWith("-") ? rule.slice(1) : rule, state: !rule.startsWith("-")
        }));
        const effective = detail.effectivePermissions || [];
        const filter = $("groupRuleFilter").value;
        $("directRuleCount").textContent = direct.length;
        $("effectiveRuleCount").textContent = effective.length;
        renderNodeTree("directRulesList", direct, filter, "本组还没有直接配置规则。", detail.name);
        renderNodeTree("effectiveRulesList", effective, filter, "暂无生效规则。", detail.name);
    }

    function renderGroupMembers(detail) {
        const members = detail.members || [];
        const container = $("groupMembersList");
        if (members.length === 0) {
            container.innerHTML = `<div class="empty-inline">该权限组目前没有显式成员${
                detail.isDefault ? "（未入组玩家仍会自动套用此默认组）" : ""
            }。</div>`;
            return;
        }

        container.innerHTML = members
            .map((m) => {
                const displayName = m.name || "未知玩家";
                const statusBadge = m.online
                    ? `<span class="badge badge-online">在线</span>`
                    : `<span class="badge badge-offline">离线</span>`;
                const expiryBadge = m.expirationTime
                    ? `<span class="badge badge-temp" title="到期时间：${escapeHtml(formatTimestamp(m.expirationTime))}">${escapeHtml(
                          formatRemaining(m.remainingSeconds)
                      )}</span>`
                    : `<span class="badge badge-perm">永久成员</span>`;
                return `
                    <div class="member-row">
                        <div class="member-info">
                            <div class="member-name-row">
                                <span class="member-name">${escapeHtml(displayName)}</span>
                                ${statusBadge}
                                ${expiryBadge}
                            </div>
                            <div class="member-sub">${escapeHtml(m.uuid)}</div>
                        </div>
                        <div class="member-actions">
                            <button type="button" class="btn btn-subtle btn-xs" data-jump-player="${escapeHtml(m.uuid)}">查看玩家</button>
                            <button type="button" class="btn btn-subtle btn-xs" data-edit-expiry-uuid="${escapeHtml(m.uuid)}" data-edit-expiry-name="${escapeHtml(displayName)}" data-edit-expiry-group="${escapeHtml(detail.name)}">改有效期</button>
                            <button type="button" class="btn btn-danger-ghost btn-xs" data-kick-member="${escapeHtml(m.uuid)}">移出</button>
                        </div>
                    </div>
                `;
            })
            .join("");
    }

    function renderGroupInheritance(detail) {
        const directParents = detail.directParents || [];
        const ancestors = detail.ancestors || [];

        const candidates = state.groups.filter(
            (g) => g.name !== detail.name && !directParents.includes(g.name)
        );
        const select = $("addParentSelect");
        if (candidates.length === 0) {
            select.innerHTML = `<option value="">没有可添加的父权限组</option>`;
            $("addParentBtn").disabled = true;
        } else {
            select.innerHTML = candidates
                .map((g) => `<option value="${escapeHtml(g.name)}">${escapeHtml(g.name)} (优先级 ${g.priority})</option>`)
                .join("");
            $("addParentBtn").disabled = false;
        }

        const directEl = $("directParentsList");
        if (directParents.length === 0) {
            directEl.innerHTML = `<div class="empty-inline">暂未继承任何父权限组</div>`;
        } else {
            directEl.innerHTML = directParents
                .map(
                    (p) => `
                        <span class="group-pill">
                            <span>${escapeHtml(p)}</span>
                            <button type="button" title="移除继承" data-remove-parent="${escapeHtml(p)}">&times;</button>
                        </span>
                    `
                )
                .join("");
        }

        const ancEl = $("allAncestorsList");
        if (ancestors.length === 0) {
            ancEl.innerHTML = `<div class="empty-inline">无祖先权限组</div>`;
        } else {
            ancEl.innerHTML = ancestors
                .map((a) => `<span class="badge badge-priority">${escapeHtml(a)}</span>`)
                .join("");
        }
    }

    /* ---------------- 视图 2：玩家权限 ---------------- */

    function renderPlayerList() {
        const container = $("playerList");
        const keyword = $("playerSearchInput").value.trim().toLowerCase();
        const onlineOnly = $("onlineOnlyToggle").checked;

        const filtered = state.players.filter((p) => {
            if (onlineOnly && !p.online) return false;
            if (!keyword) return true;
            return (
                (p.name || "").toLowerCase().includes(keyword) ||
                p.uuid.toLowerCase().includes(keyword)
            );
        });

        if (filtered.length === 0) {
            container.innerHTML = `<div class="empty-inline">没有匹配的玩家；你也可以直接在上方输入完整 UUID 后按回车查询。</div>`;
            return;
        }

        container.innerHTML = filtered
            .map((p) => {
                const selected = p.uuid === state.selectedPlayerUuid ? "selected" : "";
                const name = p.name || "未知玩家";
                const status = p.online
                    ? `<span class="badge badge-online">在线</span>`
                    : `<span class="badge badge-offline">离线</span>`;
                const groupBadges =
                    (p.groups || []).length > 0
                        ? p.groups
                              .map(
                                  (g) =>
                                      `<span class="badge ${g.isExplicit ? "badge-priority" : "badge-default"}">${escapeHtml(
                                          g.name
                                      )}${g.isExplicit ? "" : " (默认)"}</span>`
                              )
                              .join("")
                        : `<span class="muted-note">无权限组</span>`;

                return `
                    <button type="button" class="list-card ${selected}" data-select-player="${escapeHtml(p.uuid)}">
                        <div class="list-card-top">
                            <span class="list-card-title">${escapeHtml(name)}</span>
                            ${status}
                        </div>
                        <div class="list-card-desc">${escapeHtml(p.uuid)}</div>
                        <div class="list-card-meta">${groupBadges}</div>
                    </button>
                `;
            })
            .join("");
    }

    async function loadPlayerDetail(identifier, showError = true) {
        try {
            const detail = await api(`/api/players/${encodeURIComponent(identifier)}`);
            state.selectedPlayerUuid = detail.uuid;
            state.selectedPlayerDetail = detail;
            renderPlayerList();
            renderPlayerDetail();
        } catch (err) {
            if (showError) showToast(err.message, "error");
        }
    }

    function renderPlayerDetail() {
        const detail = state.selectedPlayerDetail;
        const empty = $("playerEmptyState");
        const content = $("playerDetailContent");
        if (!detail) {
            empty.classList.remove("hidden");
            content.classList.add("hidden");
            return;
        }

        empty.classList.add("hidden");
        content.classList.remove("hidden");

        const displayName = detail.name || "未知玩家";
        $("playerAvatar").textContent = displayName.slice(0, 1).toUpperCase();
        $("detailPlayerName").textContent = displayName;
        $("detailPlayerUuid").textContent = detail.uuid;

        const statusBadge = $("detailPlayerStatus");
        statusBadge.textContent = detail.online ? "在线" : "离线";
        statusBadge.className = `badge ${detail.online ? "badge-online" : "badge-offline"}`;

        const select = $("assignGroupSelect");
        if (state.groups.length === 0) {
            select.innerHTML = `<option value="">请先创建权限组</option>`;
            $("assignGroupBtn").disabled = true;
        } else {
            select.innerHTML = state.groups
                .map((g) => `<option value="${escapeHtml(g.name)}">${escapeHtml(g.name)} (优先级 ${g.priority})</option>`)
                .join("");
            $("assignGroupBtn").disabled = false;
        }

        $("playerDefaultNotice").classList.toggle("hidden", !detail.usingDefaultOnly);

        const groupsList = $("playerGroupsList");
        const groups = detail.groups || [];
        if (groups.length === 0) {
            groupsList.innerHTML = `<div class="empty-inline">该玩家当前不属于任何权限组。</div>`;
        } else {
            groupsList.innerHTML = groups
                .map((g) => {
                    const roleBadge = g.isExplicit
                        ? g.expirationTime
                            ? `<span class="badge badge-temp" title="到期时间：${escapeHtml(formatTimestamp(g.expirationTime))}">${escapeHtml(
                                  formatRemaining(g.remainingSeconds)
                              )}</span>`
                            : `<span class="badge badge-perm">永久成员</span>`
                        : `<span class="badge badge-default">自动套用默认组</span>`;

                    const actionBtns = g.isExplicit
                        ? `
                            <button type="button" class="btn btn-subtle btn-xs" data-edit-expiry-uuid="${escapeHtml(detail.uuid)}" data-edit-expiry-name="${escapeHtml(displayName)}" data-edit-expiry-group="${escapeHtml(g.name)}">改有效期</button>
                            <button type="button" class="btn btn-danger-ghost btn-xs" data-remove-player-group="${escapeHtml(g.name)}">移出组</button>
                          `
                        : `<button type="button" class="btn btn-subtle btn-xs" data-jump-group="${escapeHtml(g.name)}">查看默认组</button>`;

                    return `
                        <div class="member-row">
                            <div class="member-info">
                                <div class="member-name-row">
                                    <span class="member-name">${escapeHtml(g.name)}</span>
                                    <span class="badge badge-priority">优先级 ${g.priority}</span>
                                    ${roleBadge}
                                </div>
                                <div class="member-sub">${escapeHtml(g.description || "暂无描述")}</div>
                            </div>
                            <div class="member-actions">${actionBtns}</div>
                        </div>
                    `;
                })
                .join("");
        }

        renderPlayerEffectivePerms(detail);
    }

    function renderPlayerEffectivePerms(detail) {
        const rules = detail.effectivePermissions || [];
        $("playerEffectivePermCount").textContent = rules.length;
        renderNodeTree("playerEffectivePermsList", rules, $("playerPermFilter").value, "暂无生效的组规则。", detail.uuid);
    }

    function renderPermissionCatalog() {
        renderNodeTree("permCatalogContainer", state.permissions, $("permCatalogSearch").value,
            "暂无已注册权限节点，可在右上角注册。", "catalog");
    }

    /* ---------------- 视图 4：权限检测 ---------------- */

    function renderCheckResult(res) {
        const card = $("checkResultCard");
        card.classList.remove("hidden", "allowed", "denied");
        card.classList.add(res.allowed ? "allowed" : "denied");

        const playerName = res.player?.name || res.player?.uuid || "-";
        const groupsText =
            (res.player?.groups || []).length > 0
                ? res.player.groups.map((g) => `${g.name} (优先级 ${g.priority}${g.automatic ? " · 自动应用" : ""})`).join("，")
                : "无所属组";

        card.innerHTML = `
            <div class="check-verdict">
                <span>${res.allowed ? "✓ 允许访问" : "✕ 拒绝访问"}</span>
                <code>${escapeHtml(res.node)}</code>
            </div>
            <div class="check-detail-grid">
                <div><strong>目标玩家：</strong>${escapeHtml(playerName)}</div>
                <div><strong>所属权限组：</strong>${escapeHtml(groupsText)}</div>
                <div><strong>判定依据：</strong>${escapeHtml(res.explanation || "-")}</div>
            </div>
            ${(res.matches || []).map((hit, i) => `
                <div class="trace-row ${i === 0 ? "trace-winner" : ""}">
                    <span class="rule-state-tag ${hit.state ? "allow" : "deny"}">${i === 0 ? "生效" : "未采用"} · ${hit.state ? "允许" : "拒绝"}</span>
                    <div class="tree-node"><code>${escapeHtml(hit.rule)}</code>
                        <small>${escapeHtml(hit.path.join(" → "))} · 优先级 ${hit.priority}</small></div>
                    <span>${escapeHtml(hit.reason)}</span>
                </div>`).join("")}
        `;
    }

    /* ---------------- 事件绑定 ---------------- */

    function bindEvents() {
        document.querySelectorAll(".node-tree").forEach(tree => {
            tree.addEventListener("click", e => {
                const toggle = e.target.closest("[data-expand]");
                if (toggle) tree.querySelectorAll("details").forEach(d => d.open = toggle.dataset.expand === "yes");
                const trace = e.target.closest("[data-trace]");
                if (trace && state.selectedPlayerDetail) {
                    $("checkPlayerInput").value = state.selectedPlayerDetail.uuid;
                    $("checkNodeInput").value = trace.dataset.trace;
                    switchView("check");
                    $("checkPermForm").requestSubmit();
                }
            });
        });
        // 侧边导航
        document.querySelectorAll(".nav-item").forEach((btn) => {
            btn.addEventListener("click", () => switchView(btn.dataset.view));
        });

        // 顶部刷新与配置重载
        $("refreshAllBtn").addEventListener("click", () => refreshAll().then(() => showToast("数据已刷新")));
        $("reloadServerBtn").addEventListener("click", async () => {
            try {
                const res = await api("/api/settings/reload", { method: "POST" });
                showToast(res.message || "已重载", "success");
                await refreshAll();
            } catch (err) {
                showToast(err.message, "error");
            }
        });
        $("logoutBtn").addEventListener("click", () => {
            state.token = "";
            localStorage.removeItem(TOKEN_KEY);
            openAuthOverlay();
        });

        // 令牌验证
        $("authForm").addEventListener("submit", async (e) => {
            e.preventDefault();
            const token = $("authTokenInput").value.trim();
            if (!token) return;
            state.token = token;
            try {
                const status = await api("/api/auth/status");
                if (!status.authorized) {
                    state.token = "";
                    openAuthOverlay("令牌不正确，请检查 config.json 中的 http_server_token");
                    return;
                }
                localStorage.setItem(TOKEN_KEY, token);
                $("authTokenInput").value = "";
                closeModal("authOverlay");
                showToast("验证成功", "success");
                await refreshAll();
            } catch (err) {
                state.token = "";
                openAuthOverlay(err.message);
            }
        });

        // 弹窗关闭
        document.querySelectorAll("[data-close-modal]").forEach((btn) => {
            btn.addEventListener("click", () => closeModal(btn.dataset.closeModal));
        });

        // 权限组搜索与选择
        $("groupSearchInput").addEventListener("input", renderGroupList);
        $("groupList").addEventListener("click", (e) => {
            const btn = e.target.closest("[data-select-group]");
            if (btn) loadGroupDetail(btn.dataset.selectGroup);
        });

        // 权限组子页签
        document.querySelectorAll("[data-group-tab]").forEach((tab) => {
            tab.addEventListener("click", () => {
                state.selectedGroupTab = tab.dataset.groupTab;
                document.querySelectorAll("[data-group-tab]").forEach((t) => {
                    t.classList.toggle("active", t.dataset.groupTab === state.selectedGroupTab);
                });
                document.querySelectorAll("[data-group-panel]").forEach((p) => {
                    p.classList.toggle("active", p.dataset.groupPanel === state.selectedGroupTab);
                });
            });
        });

        // 创建权限组弹窗
        $("openCreateGroupBtn").addEventListener("click", () => {
            $("createGroupForm").reset();
            $("newGroupPriority").value = 0;
            const parentSel = $("newGroupParent");
            parentSel.innerHTML =
                `<option value="">不继承任何组</option>` +
                state.groups
                    .map((g) => `<option value="${escapeHtml(g.name)}">${escapeHtml(g.name)}</option>`)
                    .join("");
            if (state.overview?.defaultGroup) {
                parentSel.value = state.overview.defaultGroup;
            }
            openModal("createGroupModal");
            setTimeout(() => $("newGroupName").focus(), 30);
        });

        $("createGroupForm").addEventListener("submit", async (e) => {
            e.preventDefault();
            const name = $("newGroupName").value.trim();
            const description = $("newGroupDesc").value.trim();
            const priority = Number($("newGroupPriority").value) || 0;
            const parent = $("newGroupParent").value;
            try {
                const created = await api("/api/groups", {
                    method: "POST",
                    body: { name, description, priority, parents: parent ? [parent] : [] },
                });
                closeModal("createGroupModal");
                state.selectedGroupName = name;
                if (created.warnings?.length) showToast("组已创建，但部分设置失败。" + created.warnings.join(" "), "error");
                else showToast(`权限组 "${name}" 已创建`, "success");
                await refreshAll();
            } catch (err) {
                showToast(err.message, "error");
            }
        });

        // 设为 / 取消默认组
        $("toggleDefaultGroupBtn").addEventListener("click", async () => {
            const detail = state.selectedGroupDetail;
            if (!detail) return;
            const nextDefault = detail.isDefault ? "" : detail.name;
            try {
                const res = await api("/api/settings/default-group", {
                    method: "PUT",
                    body: { groupName: nextDefault },
                });
                showToast(res.message, "success");
                await refreshAll();
            } catch (err) {
                showToast(err.message, "error");
            }
        });

        $("saveDefaultMode").addEventListener("click", async () => {
            try {
                const mode = $("defaultModeSelect").value;
                await api("/api/settings/default-group", { method: "PUT", body: { groupName: state.selectedGroupDetail.name, mode } });
                showToast("已保存默认组应用方式", "success");
                await refreshAll();
            } catch (err) { showToast(err.message, "error"); }
        });

        $("deleteDefaultForm").addEventListener("submit", async e => {
            e.preventDefault();
            const name = $("deleteDefaultForm").dataset.group;
            let changed = false;
            try {
                await api("/api/settings/default-group", { method: "PUT", body: { groupName: $("replacementGroup").value } });
                changed = true;
                await api("/api/groups/" + encodeURIComponent(name), { method: "DELETE" });
                state.selectedGroupName = null;
                showToast("已删除原默认组 " + name, "success");
            } catch (err) {
                showToast((changed ? "默认组已更新，原组未删除。" : "") + err.message, "error");
            }
            closeModal("deleteDefaultModal");
            await refreshAll();
        });

        // 删除权限组
        $("deleteGroupBtn").addEventListener("click", async () => {
            const detail = state.selectedGroupDetail;
            if (!detail) return;
            if (detail.isDefault) {
                $("deleteDefaultForm").dataset.group = detail.name;
                $("deleteDefaultInfo").textContent = `将移除 ${detail.name} 的直接规则、继承关系及成员绑定。${detail.memberCount ?? detail.members.length} 名显式成员受影响。`;
                $("replacementGroup").innerHTML = '<option value="">清除默认组设置</option>' + state.groups
                    .filter(g => g.name !== detail.name)
                    .map(g => `<option value="${escapeHtml(g.name)}">改用 ${escapeHtml(g.name)}</option>`).join("");
                openModal("deleteDefaultModal");
                return;
            }
            if (!confirm(`确定删除权限组 "${detail.name}" 吗？该组的所有直接规则、继承关系和成员绑定都将被移除。`)) {
                return;
            }
            try {
                await api(`/api/groups/${encodeURIComponent(detail.name)}`, { method: "DELETE" });
                showToast(`已删除权限组 "${detail.name}"`, "success");
                state.selectedGroupName = null;
                state.selectedGroupDetail = null;
                await refreshAll();
            } catch (err) {
                showToast(err.message, "error");
            }
        });

        // 规则类型切换（允许 / 拒绝）
        $("ruleModeSwitch").addEventListener("click", (e) => {
            const btn = e.target.closest("[data-mode]");
            if (!btn) return;
            state.ruleMode = btn.dataset.mode;
            $("ruleModeSwitch").querySelectorAll("[data-mode]").forEach((b) => {
                b.classList.toggle("active", b.dataset.mode === state.ruleMode);
            });
        });

        // 添加规则
        const submitRule = async () => {
            const detail = state.selectedGroupDetail;
            if (!detail) return;
            let raw = $("newRuleInput").value.trim();
            if (!raw) return;
            let rule = raw;
            if (state.ruleMode === "deny" && !rule.startsWith("-")) {
                rule = "-" + rule;
            }
            try {
                await api(`/api/groups/${encodeURIComponent(detail.name)}/permissions`, {
                    method: "POST",
                    body: { rule },
                });
                $("newRuleInput").value = "";
                showToast(`已添加规则 ${rule}`, "success");
                await refreshAll();
            } catch (err) {
                showToast(err.message, "error");
            }
        };
        $("addRuleBtn").addEventListener("click", submitRule);
        $("newRuleInput").addEventListener("keydown", (e) => {
            if (e.key === "Enter") {
                e.preventDefault();
                submitRule();
            }
        });
        $("groupRuleFilter").addEventListener("input", () => {
            if (state.selectedGroupDetail) renderGroupRules(state.selectedGroupDetail);
        });

        // 移除规则
        $("directRulesList").addEventListener("click", async (e) => {
            const btn = e.target.closest("[data-remove-rule]");
            if (!btn || !state.selectedGroupDetail) return;
            const rule = btn.dataset.removeRule;
            try {
                await api(`/api/groups/${encodeURIComponent(state.selectedGroupDetail.name)}/permissions/remove`, {
                    method: "POST",
                    body: { rule },
                });
                showToast(`已移除规则 ${rule}`, "success");
                await refreshAll();
            } catch (err) {
                showToast(err.message, "error");
            }
        });

        // 组成员添加与操作
        bindDurationToggle("addMemberDurationPreset", "addMemberCustomHoursWrap");
        $("addMemberBtn").addEventListener("click", async () => {
            if (!state.selectedGroupDetail) return;
            const playerInput = $("addMemberInput").value.trim();
            if (!playerInput) {
                showToast("请输入玩家名或 UUID", "error");
                return;
            }
            try {
                const durationSeconds = computeDurationSeconds(
                    $("addMemberDurationPreset").value,
                    $("addMemberCustomHours").value
                );
                await api(`/api/players/${encodeURIComponent(playerInput)}/groups`, {
                    method: "POST",
                    body: { groupName: state.selectedGroupDetail.name, durationSeconds },
                });
                $("addMemberInput").value = "";
                showToast("已将玩家加入权限组", "success");
                await refreshAll();
            } catch (err) {
                showToast(err.message, "error");
            }
        });

        $("groupMembersList").addEventListener("click", async (e) => {
            const jump = e.target.closest("[data-jump-player]");
            if (jump) {
                switchView("players");
                await loadPlayerDetail(jump.dataset.jumpPlayer);
                return;
            }
            const editExp = e.target.closest("[data-edit-expiry-uuid]");
            if (editExp) {
                openExpiryModal(
                    editExp.dataset.editExpiryUuid,
                    editExp.dataset.editExpiryName,
                    editExp.dataset.editExpiryGroup
                );
                return;
            }
            const kick = e.target.closest("[data-kick-member]");
            if (kick && state.selectedGroupDetail) {
                const uuid = kick.dataset.kickMember;
                try {
                    await api(
                        `/api/players/${encodeURIComponent(uuid)}/groups/${encodeURIComponent(
                            state.selectedGroupDetail.name
                        )}`,
                        { method: "DELETE" }
                    );
                    showToast("已移出该成员", "success");
                    await refreshAll();
                } catch (err) {
                    showToast(err.message, "error");
                }
            }
        });

        // 组继承添加与移除
        $("addParentBtn").addEventListener("click", async () => {
            if (!state.selectedGroupDetail) return;
            const parent = $("addParentSelect").value;
            if (!parent) return;
            try {
                await api(`/api/groups/${encodeURIComponent(state.selectedGroupDetail.name)}/parents`, {
                    method: "POST",
                    body: { parent },
                });
                showToast(`已添加父组继承：${parent}`, "success");
                await refreshAll();
            } catch (err) {
                showToast(err.message, "error");
            }
        });

        $("directParentsList").addEventListener("click", async (e) => {
            const btn = e.target.closest("[data-remove-parent]");
            if (!btn || !state.selectedGroupDetail) return;
            const parent = btn.dataset.removeParent;
            try {
                await api(
                    `/api/groups/${encodeURIComponent(state.selectedGroupDetail.name)}/parents/${encodeURIComponent(parent)}`,
                    { method: "DELETE" }
                );
                showToast(`已移除对 "${parent}" 的继承`, "success");
                await refreshAll();
            } catch (err) {
                showToast(err.message, "error");
            }
        });

        // 权限组基础设置保存
        $("groupSettingsForm").addEventListener("submit", async (e) => {
            e.preventDefault();
            if (!state.selectedGroupDetail) return;
            const description = $("editGroupDesc").value.trim();
            const priority = Number($("editGroupPriority").value);
            if (!Number.isInteger(priority)) {
                showToast("优先级必须是整数", "error");
                return;
            }
            try {
                await api(`/api/groups/${encodeURIComponent(state.selectedGroupDetail.name)}`, {
                    method: "PUT",
                    body: { description, priority },
                });
                showToast("权限组设置已保存", "success");
                await refreshAll();
            } catch (err) {
                showToast(err.message, "error");
            }
        });

        // 玩家搜索、过滤与选择
        $("playerSearchInput").addEventListener("input", renderPlayerList);
        $("playerSearchInput").addEventListener("keydown", async (e) => {
            if (e.key === "Enter") {
                e.preventDefault();
                const val = $("playerSearchInput").value.trim();
                if (val) await loadPlayerDetail(val);
            }
        });
        $("onlineOnlyToggle").addEventListener("change", renderPlayerList);
        $("playerList").addEventListener("click", (e) => {
            const btn = e.target.closest("[data-select-player]");
            if (btn) loadPlayerDetail(btn.dataset.selectPlayer);
        });

        $("copyPlayerUuidBtn").addEventListener("click", async () => {
            if (!state.selectedPlayerDetail) return;
            try {
                await navigator.clipboard.writeText(state.selectedPlayerDetail.uuid);
                showToast("已复制 UUID", "success");
            } catch {
                showToast("复制失败，请手动选择复制", "error");
            }
        });

        $("quickCheckPlayerBtn").addEventListener("click", () => {
            if (!state.selectedPlayerDetail) return;
            $("checkPlayerInput").value = state.selectedPlayerDetail.name || state.selectedPlayerDetail.uuid;
            switchView("check");
            setTimeout(() => $("checkNodeInput").focus(), 30);
        });

        // 玩家详情：分配组与移出组
        bindDurationToggle("assignDurationPreset", "assignCustomHoursWrap");
        $("assignGroupBtn").addEventListener("click", async () => {
            if (!state.selectedPlayerDetail) return;
            const groupName = $("assignGroupSelect").value;
            if (!groupName) return;
            try {
                const durationSeconds = computeDurationSeconds(
                    $("assignDurationPreset").value,
                    $("assignCustomHours").value
                );
                await api(`/api/players/${encodeURIComponent(state.selectedPlayerDetail.uuid)}/groups`, {
                    method: "POST",
                    body: { groupName, durationSeconds },
                });
                showToast(`已将玩家加入 "${groupName}"`, "success");
                await refreshAll();
            } catch (err) {
                showToast(err.message, "error");
            }
        });

        $("playerGroupsList").addEventListener("click", async (e) => {
            const editExp = e.target.closest("[data-edit-expiry-uuid]");
            if (editExp) {
                openExpiryModal(
                    editExp.dataset.editExpiryUuid,
                    editExp.dataset.editExpiryName,
                    editExp.dataset.editExpiryGroup
                );
                return;
            }
            const jumpGroup = e.target.closest("[data-jump-group]");
            if (jumpGroup) {
                switchView("groups");
                await loadGroupDetail(jumpGroup.dataset.jumpGroup);
                return;
            }
            const removeBtn = e.target.closest("[data-remove-player-group]");
            if (removeBtn && state.selectedPlayerDetail) {
                const groupName = removeBtn.dataset.removePlayerGroup;
                try {
                    await api(
                        `/api/players/${encodeURIComponent(state.selectedPlayerDetail.uuid)}/groups/${encodeURIComponent(
                            groupName
                        )}`,
                        { method: "DELETE" }
                    );
                    showToast(`已从 "${groupName}" 移出`, "success");
                    await refreshAll();
                } catch (err) {
                    showToast(err.message, "error");
                }
            }
        });

        $("playerPermFilter").addEventListener("input", () => {
            if (state.selectedPlayerDetail) renderPlayerEffectivePerms(state.selectedPlayerDetail);
        });

        // 修改有效期弹窗
        bindDurationToggle("expiryPresetSelect", "expiryCustomHoursWrap");
        $("expiryAction").addEventListener("change", () => {
            const reset = $("expiryAction").value === "set";
            const preset = $("expiryPresetSelect");
            preset.options[0].disabled = !reset;
            if (!reset && preset.value === "0") preset.value = "86400";
        });
        $("expiryForm").addEventListener("submit", async (e) => {
            e.preventDefault();
            if (!state.expiryTarget) return;
            try {
                const durationSeconds = computeDurationSeconds(
                    $("expiryPresetSelect").value,
                    $("expiryCustomHours").value
                );
                const { uuid, groupName } = state.expiryTarget;
                const res = await api(
                    `/api/players/${encodeURIComponent(uuid)}/groups/${encodeURIComponent(groupName)}/expiry`,
                    { method: "PUT", body: { durationSeconds, action: $("expiryAction").value } }
                );
                closeModal("expiryModal");
                showToast(res.message || "有效期已更新", "success");
                await refreshAll();
            } catch (err) {
                showToast(err.message, "error");
            }
        });

        // 权限节点库搜索、注册与快捷授权
        $("permCatalogSearch").addEventListener("input", renderPermissionCatalog);
        $("openRegisterPermBtn").addEventListener("click", () => {
            $("registerPermForm").reset();
            openModal("registerPermModal");
            setTimeout(() => $("regPermName").focus(), 30);
        });
        $("registerPermForm").addEventListener("submit", async (e) => {
            e.preventDefault();
            const name = $("regPermName").value.trim();
            const description = $("regPermDesc").value.trim();
            const defaultValue = $("regPermDefault").checked;
            try {
                await api("/api/permissions", {
                    method: "POST",
                    body: { name, description, defaultValue },
                });
                closeModal("registerPermModal");
                showToast(`权限节点 "${name}" 已保存`, "success");
                await refreshAll();
            } catch (err) {
                showToast(err.message, "error");
            }
        });

        $("permCatalogContainer").addEventListener("click", async (e) => {
            const btn = e.target.closest("[data-quick-rule]");
            if (!btn) return;
            const targetGroup = $("permGroupTargetSelect").value;
            if (!targetGroup) {
                showToast("请先创建一个权限组", "error");
                return;
            }
            const rule = btn.dataset.quickRule;
            try {
                await api(`/api/groups/${encodeURIComponent(targetGroup)}/permissions`, {
                    method: "POST",
                    body: { rule },
                });
                showToast(`已向 "${targetGroup}" 添加规则 ${rule}`, "success");
                await refreshAll();
            } catch (err) {
                showToast(err.message, "error");
            }
        });

        // 实时权限检测
        $("checkPermForm").addEventListener("submit", async (e) => {
            e.preventDefault();
            const player = $("checkPlayerInput").value.trim();
            const node = $("checkNodeInput").value.trim();
            if (!player || !node) return;
            $("checkResultCard").classList.add("hidden");
            try {
                const res = await api(
                    `/api/check?player=${encodeURIComponent(player)}&node=${encodeURIComponent(node)}`
                );
                renderCheckResult(res);
            } catch (err) {
                showToast(err.message, "error");
            }
        });
    }

    function openExpiryModal(uuid, playerName, groupName) {
        state.expiryTarget = { uuid, groupName };
        $("expiryTargetDesc").textContent = `玩家：${playerName} · 权限组：${groupName}`;
        const isTemp = state.selectedGroupDetail?.name === groupName
            && state.selectedGroupDetail.members.some(m => m.uuid === uuid && m.expirationTime)
            || state.selectedPlayerDetail?.uuid === uuid
            && state.selectedPlayerDetail.groups.some(g => g.name === groupName && g.expirationTime);
        $("expiryAction").value = isTemp ? "extend" : "set";
        $("expiryPresetSelect").value = "86400";
        $("expiryAction").dispatchEvent(new Event("change"));
        $("expiryCustomHoursWrap").classList.add("hidden");
        openModal("expiryModal");
    }

    bindEvents();
    checkAuthAndBoot();
})();
