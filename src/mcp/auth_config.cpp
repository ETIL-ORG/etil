// Copyright (c) 2026 Mark Deazley. All rights reserved.
// SPDX-License-Identifier: BSD-3-Clause

#ifdef ETIL_JWT_ENABLED

#include "etil/mcp/auth_config.hpp"

#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <sstream>
#include <stdexcept>

namespace etil::mcp {

namespace {

/// Read entire file into a string.  Throws on failure.
std::string read_file(const std::string& path) {
    std::ifstream ifs(path);
    if (!ifs.is_open()) {
        throw std::runtime_error("Cannot open file: " + path);
    }
    std::ostringstream ss;
    ss << ifs.rdbuf();
    return ss.str();
}

/// Try to read a JSON file.  Returns nullopt if the file doesn't exist.
/// Throws on parse errors.
std::optional<nlohmann::json> try_read_json(const std::string& path,
                                             const std::string& label) {
    if (!std::filesystem::exists(path)) return std::nullopt;
    auto content = read_file(path);
    try {
        return nlohmann::json::parse(content);
    } catch (const nlohmann::json::parse_error& e) {
        throw std::runtime_error("Failed to parse " + label + " '" + path +
                                 "': " + e.what());
    }
}

// --- Field-reading helpers ---

void read_bool(const nlohmann::json& obj, const char* key, bool& out) {
    if (obj.contains(key) && obj[key].is_boolean()) {
        out = obj[key].get<bool>();
    }
}

void read_int(const nlohmann::json& obj, const char* key, int& out) {
    if (obj.contains(key) && obj[key].is_number_integer()) {
        out = obj[key].get<int>();
    }
}

void read_int64(const nlohmann::json& obj, const char* key, int64_t& out) {
    if (obj.contains(key) && obj[key].is_number_integer()) {
        out = obj[key].get<int64_t>();
    }
}

void read_string_array(const nlohmann::json& obj, const char* key,
                       std::vector<std::string>& out) {
    if (obj.contains(key) && obj[key].is_array()) {
        for (const auto& elem : obj[key]) {
            if (elem.is_string()) {
                out.push_back(elem.get<std::string>());
            }
        }
    }
}

/// Parse a single ChannelAction from its lowercase JSON string form.
/// Returns ChannelAction::None for unrecognized names (silent skip).
etil::manifold::ChannelAction action_from_string(const std::string& s) {
    using etil::manifold::ChannelAction;
    if (s == "read")       return ChannelAction::Read;
    if (s == "write")      return ChannelAction::Write;
    if (s == "route")      return ChannelAction::Route;
    if (s == "introspect") return ChannelAction::Introspect;
    return ChannelAction::None;
}

/// Stringify a ChannelAction for serialization.
const char* action_to_string(etil::manifold::ChannelAction a) {
    using etil::manifold::ChannelAction;
    switch (a) {
        case ChannelAction::Read:       return "read";
        case ChannelAction::Write:      return "write";
        case ChannelAction::Route:      return "route";
        case ChannelAction::Introspect: return "introspect";
        default:                        return "";
    }
}

/// Parse "channel_grants": [ { pattern, actions:[...], effect } ] into
/// a vector<ChannelGrant>. Unrecognized action strings are silently
/// skipped; missing `effect` defaults to "allow". An invalid entry
/// (missing pattern, or effect not in {allow,deny}) is skipped whole.
void read_channel_grants(const nlohmann::json& obj, const char* key,
                         std::vector<etil::manifold::ChannelGrant>& out) {
    using etil::manifold::ChannelGrant;
    if (!obj.contains(key) || !obj[key].is_array()) return;
    for (const auto& elem : obj[key]) {
        if (!elem.is_object()) continue;
        ChannelGrant g;
        if (!elem.contains("pattern") || !elem["pattern"].is_string()) continue;
        g.pattern = elem["pattern"].get<std::string>();
        uint8_t mask = 0;
        if (elem.contains("actions") && elem["actions"].is_array()) {
            for (const auto& a : elem["actions"]) {
                if (!a.is_string()) continue;
                mask |= static_cast<uint8_t>(action_from_string(a.get<std::string>()));
            }
        }
        g.actions = mask;
        g.effect = ChannelGrant::Effect::Allow;
        if (elem.contains("effect") && elem["effect"].is_string()) {
            const auto s = elem["effect"].get<std::string>();
            if (s == "deny")  g.effect = ChannelGrant::Effect::Deny;
            else if (s != "allow") continue;  // unrecognized → skip
        }
        out.push_back(std::move(g));
    }
}

/// Parse "services_call_grants": [ { pattern, effect } ] into a
/// vector<ServiceGrant>. Mirrors read_channel_grants but without the
/// actions bitmask (services have a single allow/deny per pattern,
/// per 20260502D §9). Missing `effect` defaults to "allow"; an entry
/// missing pattern is skipped.
void read_service_grants(const nlohmann::json& obj, const char* key,
                         std::vector<etil::mcp::ServiceGrant>& out) {
    using etil::mcp::ServiceGrant;
    if (!obj.contains(key) || !obj[key].is_array()) return;
    for (const auto& elem : obj[key]) {
        if (!elem.is_object()) continue;
        if (!elem.contains("pattern") || !elem["pattern"].is_string()) continue;
        ServiceGrant g;
        g.pattern = elem["pattern"].get<std::string>();
        g.effect = ServiceGrant::Effect::Allow;
        if (elem.contains("effect") && elem["effect"].is_string()) {
            const auto s = elem["effect"].get<std::string>();
            if (s == "deny")  g.effect = ServiceGrant::Effect::Deny;
            else if (s != "allow") continue;  // unrecognized → skip whole entry
        }
        out.push_back(std::move(g));
    }
}

/// Serialize vector<ServiceGrant> back to JSON, symmetric with
/// read_service_grants above.
nlohmann::json service_grants_to_json(
    const std::vector<etil::mcp::ServiceGrant>& grants) {
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& g : grants) {
        nlohmann::json j;
        j["pattern"] = g.pattern;
        j["effect"] = (g.effect == etil::mcp::ServiceGrant::Effect::Deny)
                          ? "deny" : "allow";
        arr.push_back(std::move(j));
    }
    return arr;
}

/// Serialize a vector<ChannelGrant> back to JSON, symmetric with
/// read_channel_grants above.
nlohmann::json channel_grants_to_json(
    const std::vector<etil::manifold::ChannelGrant>& grants) {
    using etil::manifold::ChannelAction;
    using etil::manifold::ChannelGrant;
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& g : grants) {
        nlohmann::json j;
        j["pattern"] = g.pattern;
        nlohmann::json actions = nlohmann::json::array();
        if (g.actions & static_cast<uint8_t>(ChannelAction::Read))
            actions.push_back(action_to_string(ChannelAction::Read));
        if (g.actions & static_cast<uint8_t>(ChannelAction::Write))
            actions.push_back(action_to_string(ChannelAction::Write));
        if (g.actions & static_cast<uint8_t>(ChannelAction::Route))
            actions.push_back(action_to_string(ChannelAction::Route));
        if (g.actions & static_cast<uint8_t>(ChannelAction::Introspect))
            actions.push_back(action_to_string(ChannelAction::Introspect));
        j["actions"] = std::move(actions);
        j["effect"] = (g.effect == ChannelGrant::Effect::Deny) ? "deny" : "allow";
        arr.push_back(std::move(j));
    }
    return arr;
}

// --- Section parsers ---

/// Parse "roles" and "default_role" from JSON into config.
void parse_roles(AuthConfig& config, const nlohmann::json& j) {
    if (j.contains("roles") && j["roles"].is_object()) {
        for (auto& [role_name, role_json] : j["roles"].items()) {
            RolePermissions perms;

            // --- System ---
            read_int(role_json, "max_sessions", perms.max_sessions);
            read_int(role_json, "instruction_budget", perms.instruction_budget);
            read_bool(role_json, "allowlist_admin", perms.allowlist_admin);
            read_bool(role_json, "list_sessions", perms.list_sessions);
            read_bool(role_json, "session_kick", perms.session_kick);
            read_bool(role_json, "send_system_notification",
                      perms.send_system_notification);
            read_bool(role_json, "send_user_notification",
                      perms.send_user_notification);
            read_bool(role_json, "role_admin", perms.role_admin);
            read_int(role_json, "session_idle_timeout_seconds",
                     perms.session_idle_timeout_seconds);
            read_int(role_json, "interpret_execution_limit",
                     perms.interpret_execution_limit);
            read_int(role_json, "session_execution_limit",
                     perms.session_execution_limit);

            // --- LVFS ---
            // Backward compat: file_io → lvfs_modify
            bool has_file_io = role_json.contains("file_io") &&
                               role_json["file_io"].is_boolean();
            if (has_file_io) {
                perms.lvfs_modify = role_json["file_io"].get<bool>();
            }
            // New name takes precedence
            read_bool(role_json, "lvfs_modify", perms.lvfs_modify);
            read_int64(role_json, "disk_quota", perms.disk_quota);

            // --- Network Client ---
            // Backward compat: http_domains → net_client_domains
            read_string_array(role_json, "http_domains",
                              perms.net_client_domains);
            // New name overwrites if present
            if (role_json.contains("net_client_domains") &&
                role_json["net_client_domains"].is_array()) {
                perms.net_client_domains.clear();
                read_string_array(role_json, "net_client_domains",
                                  perms.net_client_domains);
            }
            read_bool(role_json, "net_client_allowed",
                      perms.net_client_allowed);
            // Infer net_client_allowed from non-empty domains
            if (!perms.net_client_domains.empty() &&
                !role_json.contains("net_client_allowed")) {
                perms.net_client_allowed = true;
            }
            read_int(role_json, "net_client_quota", perms.net_client_quota);

            // --- Network Server (schema only) ---
            read_bool(role_json, "net_server_bind", perms.net_server_bind);
            read_bool(role_json, "net_server_tcp", perms.net_server_tcp);
            read_bool(role_json, "net_server_udp", perms.net_server_udp);

            // --- Code Execution ---
            read_bool(role_json, "evaluate", perms.evaluate);
            read_bool(role_json, "evaluate_tainted", perms.evaluate_tainted);

            // --- Database (MongoDB) ---
            read_bool(role_json, "mongo_access", perms.mongo_access);
            read_int(role_json, "mongo_query_quota", perms.mongo_query_quota);

            // --- Channels (Manifold I/O pipeline) ---
            read_bool(role_json, "channels_enabled", perms.channels_enabled);
            read_channel_grants(role_json, "channel_grants",
                                perms.channel_grants);
            read_int(role_json, "channel_publish_quota",
                     perms.channel_publish_quota);
            read_int(role_json, "channel_subscribe_quota",
                     perms.channel_subscribe_quota);
            read_bool(role_json, "channels_route_admin",
                      perms.channels_route_admin);
            read_bool(role_json, "channels_network_sink",
                      perms.channels_network_sink);

            // --- MCP SSE inbound ---
            read_bool(role_json, "receive_client_notification",
                      perms.receive_client_notification);
            read_bool(role_json, "receive_progress", perms.receive_progress);
            read_bool(role_json, "receive_cancelled", perms.receive_cancelled);
            read_bool(role_json, "receive_roots_changed",
                      perms.receive_roots_changed);
            read_int(role_json, "mcp_subscribe_quota",
                     perms.mcp_subscribe_quota);

            // --- Cross-Session Services (Layer B per 20260502D §9) ---
            read_bool(role_json, "services_enabled", perms.services_enabled);
            read_bool(role_json, "services_register", perms.services_register);
            read_bool(role_json, "services_detach",   perms.services_detach);
            read_service_grants(role_json, "services_call_grants",
                                perms.services_call_grants);
            read_bool(role_json, "services_admin",    perms.services_admin);

            config.roles[role_name] = std::move(perms);
        }
    }

    // Default role
    if (j.contains("default_role") && j["default_role"].is_string()) {
        config.default_role = j["default_role"].get<std::string>();
    }
}

/// Parse "user_roles" from JSON into config.
void parse_users(AuthConfig& config, const nlohmann::json& j) {
    if (j.contains("user_roles") && j["user_roles"].is_object()) {
        for (auto& [user_id, role] : j["user_roles"].items()) {
            if (role.is_string()) {
                config.user_roles[user_id] = role.get<std::string>();
            }
        }
    }
}

/// Parse JWT keys, TTL, and OAuth providers from JSON into config.
void parse_keys(AuthConfig& config, const nlohmann::json& j) {
    // JWT key files — read PEM content from referenced files
    if (j.contains("jwt_private_key_file") &&
        j["jwt_private_key_file"].is_string()) {
        config.jwt_private_key =
            read_file(j["jwt_private_key_file"].get<std::string>());
    }

    if (j.contains("jwt_public_key_file") &&
        j["jwt_public_key_file"].is_string()) {
        config.jwt_public_key =
            read_file(j["jwt_public_key_file"].get<std::string>());
    }

    // TTL
    if (j.contains("jwt_ttl_seconds") &&
        j["jwt_ttl_seconds"].is_number_integer()) {
        config.jwt_ttl_seconds = j["jwt_ttl_seconds"].get<int>();
    }

    // Parse OAuth providers
    if (j.contains("providers") && j["providers"].is_object()) {
        for (auto& [provider_name, provider_json] : j["providers"].items()) {
            OAuthProviderConfig prov;

            if (provider_json.contains("enabled") &&
                provider_json["enabled"].is_boolean()) {
                prov.enabled = provider_json["enabled"].get<bool>();
            }

            if (provider_json.contains("client_id") &&
                provider_json["client_id"].is_string()) {
                prov.client_id = provider_json["client_id"].get<std::string>();
            }

            if (provider_json.contains("client_secret") &&
                provider_json["client_secret"].is_string()) {
                prov.client_secret =
                    provider_json["client_secret"].get<std::string>();
            }

            config.providers[provider_name] = std::move(prov);
        }
    }
}

} // anonymous namespace

AuthConfig AuthConfig::from_directory(const std::string& dir_path) {
    AuthConfig config;

    auto roles_json = try_read_json(dir_path + "/roles.json", "roles config");
    auto keys_json = try_read_json(dir_path + "/keys.json", "keys config");
    auto users_json = try_read_json(dir_path + "/users.json", "users config");

    if (roles_json) parse_roles(config, *roles_json);
    if (users_json) parse_users(config, *users_json);
    if (keys_json)  parse_keys(config, *keys_json);

    return config;
}

AuthConfig AuthConfig::from_file(const std::string& path) {
    auto content = read_file(path);

    nlohmann::json j;
    try {
        j = nlohmann::json::parse(content);
    } catch (const nlohmann::json::parse_error& e) {
        throw std::runtime_error("Failed to parse auth config '" + path +
                                 "': " + e.what());
    }

    AuthConfig config;
    parse_roles(config, j);
    parse_users(config, j);
    parse_keys(config, j);

    return config;
}

std::string AuthConfig::role_for(const std::string& user_id) const {
    auto it = user_roles.find(user_id);
    if (it != user_roles.end()) {
        return it->second;
    }
    return default_role;
}

const RolePermissions*
AuthConfig::permissions_for(const std::string& user_id) const {
    auto role = role_for(user_id);
    auto it = roles.find(role);
    if (it != roles.end()) {
        return &it->second;
    }
    return nullptr;
}

RolePermissions
AuthConfig::parse_role_permissions(const nlohmann::json& j) {
    RolePermissions perms;
    // Reuse the same field readers as parse_roles(), but on a single role object.
    read_int(j, "max_sessions", perms.max_sessions);
    read_int(j, "instruction_budget", perms.instruction_budget);
    read_bool(j, "allowlist_admin", perms.allowlist_admin);
    read_bool(j, "list_sessions", perms.list_sessions);
    read_bool(j, "session_kick", perms.session_kick);
    read_bool(j, "send_system_notification", perms.send_system_notification);
    read_bool(j, "send_user_notification", perms.send_user_notification);
    read_bool(j, "role_admin", perms.role_admin);
    read_int(j, "session_idle_timeout_seconds",
             perms.session_idle_timeout_seconds);
    read_int(j, "interpret_execution_limit",
             perms.interpret_execution_limit);
    read_int(j, "session_execution_limit",
             perms.session_execution_limit);
    // LVFS
    bool has_file_io = j.contains("file_io") && j["file_io"].is_boolean();
    if (has_file_io) perms.lvfs_modify = j["file_io"].get<bool>();
    read_bool(j, "lvfs_modify", perms.lvfs_modify);
    read_int64(j, "disk_quota", perms.disk_quota);
    // Network Client
    read_string_array(j, "http_domains", perms.net_client_domains);
    if (j.contains("net_client_domains") && j["net_client_domains"].is_array()) {
        perms.net_client_domains.clear();
        read_string_array(j, "net_client_domains", perms.net_client_domains);
    }
    read_bool(j, "net_client_allowed", perms.net_client_allowed);
    if (!perms.net_client_domains.empty() && !j.contains("net_client_allowed")) {
        perms.net_client_allowed = true;
    }
    read_int(j, "net_client_quota", perms.net_client_quota);
    // Network Server
    read_bool(j, "net_server_bind", perms.net_server_bind);
    read_bool(j, "net_server_tcp", perms.net_server_tcp);
    read_bool(j, "net_server_udp", perms.net_server_udp);
    // Code Execution
    read_bool(j, "evaluate", perms.evaluate);
    read_bool(j, "evaluate_tainted", perms.evaluate_tainted);
    // Database
    read_bool(j, "mongo_access", perms.mongo_access);
    read_int(j, "mongo_query_quota", perms.mongo_query_quota);
    // Channels (Manifold)
    read_bool(j, "channels_enabled", perms.channels_enabled);
    read_channel_grants(j, "channel_grants", perms.channel_grants);
    read_int(j, "channel_publish_quota", perms.channel_publish_quota);
    read_int(j, "channel_subscribe_quota", perms.channel_subscribe_quota);
    read_bool(j, "channels_route_admin", perms.channels_route_admin);
    read_bool(j, "channels_network_sink", perms.channels_network_sink);
    // MCP SSE inbound
    read_bool(j, "receive_client_notification",
              perms.receive_client_notification);
    read_bool(j, "receive_progress", perms.receive_progress);
    read_bool(j, "receive_cancelled", perms.receive_cancelled);
    read_bool(j, "receive_roots_changed", perms.receive_roots_changed);
    read_int(j, "mcp_subscribe_quota", perms.mcp_subscribe_quota);
    // Cross-Session Services
    read_bool(j, "services_enabled", perms.services_enabled);
    read_bool(j, "services_register", perms.services_register);
    read_bool(j, "services_detach", perms.services_detach);
    read_service_grants(j, "services_call_grants", perms.services_call_grants);
    read_bool(j, "services_admin", perms.services_admin);
    return perms;
}

namespace {

nlohmann::json role_to_json(const RolePermissions& p) {
    nlohmann::json j;
    // System
    j["max_sessions"] = p.max_sessions;
    j["instruction_budget"] = p.instruction_budget;
    j["allowlist_admin"] = p.allowlist_admin;
    j["list_sessions"] = p.list_sessions;
    j["session_kick"] = p.session_kick;
    j["send_system_notification"] = p.send_system_notification;
    j["send_user_notification"] = p.send_user_notification;
    j["role_admin"] = p.role_admin;
    j["session_idle_timeout_seconds"] = p.session_idle_timeout_seconds;
    j["interpret_execution_limit"] = p.interpret_execution_limit;
    j["session_execution_limit"] = p.session_execution_limit;
    // LVFS
    j["lvfs_modify"] = p.lvfs_modify;
    j["disk_quota"] = p.disk_quota;
    // Network Client
    j["net_client_allowed"] = p.net_client_allowed;
    j["net_client_domains"] = p.net_client_domains;
    j["net_client_quota"] = p.net_client_quota;
    // Network Server
    j["net_server_bind"] = p.net_server_bind;
    j["net_server_tcp"] = p.net_server_tcp;
    j["net_server_udp"] = p.net_server_udp;
    // Code Execution
    j["evaluate"] = p.evaluate;
    j["evaluate_tainted"] = p.evaluate_tainted;
    // Database
    j["mongo_access"] = p.mongo_access;
    j["mongo_query_quota"] = p.mongo_query_quota;
    // Channels (Manifold)
    j["channels_enabled"] = p.channels_enabled;
    j["channel_grants"] = channel_grants_to_json(p.channel_grants);
    j["channel_publish_quota"] = p.channel_publish_quota;
    j["channel_subscribe_quota"] = p.channel_subscribe_quota;
    j["channels_route_admin"] = p.channels_route_admin;
    j["channels_network_sink"] = p.channels_network_sink;
    // MCP SSE inbound
    j["receive_client_notification"] = p.receive_client_notification;
    j["receive_progress"] = p.receive_progress;
    j["receive_cancelled"] = p.receive_cancelled;
    j["receive_roots_changed"] = p.receive_roots_changed;
    j["mcp_subscribe_quota"] = p.mcp_subscribe_quota;
    // Cross-Session Services
    j["services_enabled"] = p.services_enabled;
    j["services_register"] = p.services_register;
    j["services_detach"] = p.services_detach;
    j["services_call_grants"] = service_grants_to_json(p.services_call_grants);
    j["services_admin"] = p.services_admin;
    return j;
}

} // anonymous namespace

nlohmann::json AuthConfig::roles_to_json() const {
    nlohmann::json j;
    nlohmann::json roles_obj;
    for (const auto& [name, perms] : roles) {
        roles_obj[name] = role_to_json(perms);
    }
    j["roles"] = roles_obj;
    j["default_role"] = default_role;
    return j;
}

nlohmann::json AuthConfig::users_to_json() const {
    nlohmann::json j;
    nlohmann::json user_roles_obj;
    for (const auto& [user_id, role] : user_roles) {
        user_roles_obj[user_id] = role;
    }
    j["user_roles"] = user_roles_obj;
    return j;
}

void AuthConfig::write_json_atomic(const std::string& path,
                                   const nlohmann::json& j) {
    std::string tmp_path = path + ".tmp";
    {
        std::ofstream ofs(tmp_path);
        if (!ofs.is_open()) {
            throw std::runtime_error("Cannot open for writing: " + tmp_path);
        }
        ofs << j.dump(2) << "\n";
        ofs.flush();
        if (ofs.fail()) {
            throw std::runtime_error("Write failed: " + tmp_path);
        }
    }
    std::filesystem::rename(tmp_path, path);
}

} // namespace etil::mcp

#endif // ETIL_JWT_ENABLED
