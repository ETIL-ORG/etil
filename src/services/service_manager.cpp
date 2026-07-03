// Copyright (c) 2026 Mark Deazley. All rights reserved.
// SPDX-License-Identifier: BSD-3-Clause

#include "etil/services/service_manager.hpp"

#include "etil/core/dictionary.hpp"
#include "etil/core/execution_context.hpp"
#include "etil/core/heap_map.hpp"
#include "etil/core/heap_object.hpp"
#include "etil/core/interpreter.hpp"
#include "etil/core/interpreter_bootstrap.hpp"
#include "etil/core/json_primitives.hpp"
#include "etil/core/logging.hpp"
#include "etil/core/value_helpers.hpp"
#include "etil/core/word_impl.hpp"
#include "etil/manifold/message.hpp"
#include "etil/manifold/service.hpp"
#include "etil/manifold/sink.hpp"
#include "etil/manifold/subject.hpp"

#include <chrono>
#include <nlohmann/json.hpp>
#include <ostream>
#include <streambuf>
#include <typeindex>

namespace etil::services {

namespace {

auto& log() {
    static auto logger = etil::core::logging::get("etil.services");
    return logger;
}

// Discard streambuf — the services-bundle's stdout/stderr default to
// /dev/null. Phase 4+ will reroute per-handler output to the caller's
// session buffer; for Phase 4 the test harness inspects ctx state
// directly rather than out streams.
class NullBuf : public std::streambuf {
protected:
    int_type overflow(int_type ch) override { return ch; }
};

std::unique_ptr<std::ostream> make_null_stream() {
    static NullBuf null_buf;
    return std::make_unique<std::ostream>(&null_buf);
}

// Per-thread pointer to the in-flight ServiceRequest. Set by
// invoke_handler before execute_xt and cleared on return so handler-
// side TIL primitives (Phase 5+: <reply>) can identify their request.
thread_local const ServiceRequest* tl_current_request = nullptr;

class CurrentRequestGuard {
public:
    explicit CurrentRequestGuard(const ServiceRequest* req) {
        prev_ = tl_current_request;
        tl_current_request = req;
    }
    ~CurrentRequestGuard() { tl_current_request = prev_; }
private:
    const ServiceRequest* prev_;
};

int64_t now_us() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

constexpr const char* kWildcardPattern = "etil.service.**.req";
constexpr const char* kServicePrefix   = "etil.service.";
constexpr const char* kServiceSuffix   = ".req";

constexpr const char* kAuditRegistered  = "etil.aaa.audit.service.registered";
constexpr const char* kAuditUnregistered= "etil.aaa.audit.service.unregistered";
constexpr const char* kAuditDetached    = "etil.aaa.audit.service.detached";
constexpr const char* kAuditCalled      = "etil.aaa.audit.service.called";
constexpr const char* kAuditFailed      = "etil.aaa.audit.service.failed";
constexpr const char* kAuditMalformed   = "etil.aaa.audit.service.malformed-request";
constexpr const char* kAuditUnknown     = "etil.aaa.audit.service.unknown";
constexpr const char* kAuditCycle       = "etil.aaa.audit.service.cycle-detected";

// Strict service-name allowlist (SM9). Names are concatenated into
// channel patterns (etil.service.<name>.req / .reply.<id>), so an
// unvalidated name could inject wildcards (name="**") or collide with the
// reserved req/reply segments, or masquerade as a system channel. Allow
// only lowercase alnum plus '.', '_', '-'; bounded length; no wildcards;
// no empty/leading/trailing/double dots; no reserved segment or prefix.
constexpr size_t kMaxServiceNameLen = 128;
constexpr size_t kMaxServices = 4096;  // global registration cap (SM8)

// Handler execution bounds (SM4). Generous enough for real handler work,
// tight enough that a runaway can't wedge the shared bundle indefinitely.
constexpr uint64_t kHandlerInstructionBudget = 500'000'000ULL;
constexpr size_t   kHandlerMaxCallDepth      = 1000;
constexpr double   kHandlerTimeoutSeconds    = 10.0;

bool is_valid_service_name(const std::string& name) {
    if (name.empty() || name.size() > kMaxServiceNameLen) return false;
    for (char c : name) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') ||
                        c == '.' || c == '_' || c == '-';
        if (!ok) return false;  // rejects '*', whitespace, path separators, etc.
    }
    if (name.front() == '.' || name.back() == '.') return false;
    if (name.find("..") != std::string::npos) return false;
    // Split on '.' and reject reserved segments / prefixes.
    size_t pos = 0;
    bool first = true;
    while (pos <= name.size()) {
        size_t dot = name.find('.', pos);
        if (dot == std::string::npos) dot = name.size();
        std::string seg = name.substr(pos, dot - pos);
        if (seg == "req" || seg == "reply") return false;
        if (first && (seg == "system" || seg == "etil")) return false;
        first = false;
        if (dot == name.size()) break;
        pos = dot + 1;
    }
    return true;
}

constexpr const char* kTagRequestId      = "service-request-id";
constexpr const char* kTagReplyChannel   = "service-reply-channel";
constexpr const char* kTagCallerSession  = "service-caller-session";
constexpr const char* kTagCallChain      = "service-call-chain";

} // namespace

ServiceEntry::~ServiceEntry() {
    if (handler_xt) {
        handler_xt->release();
        handler_xt = nullptr;
    }
}

const ServiceRequest* ServiceManager::current_request() {
    return tl_current_request;
}

ServiceManager::ServiceManager(etil::manifold::ChannelService* channels,
                               std::ostream* out, std::ostream* err)
    : channels_(channels)
    , out_sink_(out ? nullptr : make_null_stream())
    , err_sink_(err ? nullptr : make_null_stream()) {
    std::ostream& bundle_out = out ? *out : *out_sink_;
    std::ostream& bundle_err = err ? *err : *err_sink_;
    bundle_ = etil::core::bootstrap_interpreter(
        etil::core::BootstrapMode::Mcp,
        bundle_out,
        bundle_err,
        /*startup_files=*/{});

    // Wire the bundle's ctx so handler-side TIL primitives (<reply>,
    // <call>, channel-publish, etc.) can reach Manifold and the
    // service manager itself. invoke_handler swaps in the
    // registrant's session_id + permissions per call; channels and
    // services pointers stay set across the manager's lifetime.
    auto& bundle_ctx = bundle_->interp->context();
    if (channels_) bundle_ctx.set_channels(channels_);
    bundle_ctx.set_services(this);

    if (channels_) {
        start_drain_thread();
    }
}

ServiceManager::~ServiceManager() {
    stop_drain_thread();

    // Each ServiceEntry releases its own handler_xt ref in ~ServiceEntry,
    // so clearing the maps (dropping the last shared_ptr to each entry) is
    // all that's needed. The drain thread is already joined.
    std::lock_guard<std::mutex> lock(services_mu_);
    services_.clear();
    handle_to_name_.clear();
}

etil::core::Dictionary& ServiceManager::dict() {
    return *bundle_->dict;
}

etil::core::Interpreter& ServiceManager::interp() {
    return *bundle_->interp;
}

// --- Registry --------------------------------------------------------------

ServiceHandle ServiceManager::register_handler(
    std::string name,
    etil::core::WordImpl* xt,
    std::string owner_session_id,
    const etil::mcp::RolePermissions* owner_perms) {

    if (!xt) return 0;
    if (!is_valid_service_name(name)) return 0;  // SM9

    auto entry = std::make_shared<ServiceEntry>();
    entry->handle = next_handle_.fetch_add(1, std::memory_order_relaxed);
    entry->name = name;
    entry->owner_session_id = std::move(owner_session_id);
    entry->handler_xt = xt;
    // The entry owns exactly one ref for its whole lifetime; ~ServiceEntry
    // releases it. Take the ref here at construction (not after the
    // duplicate/cap checks) so an entry we build but never insert releases
    // cleanly on scope exit instead of over-releasing a ref it never took.
    xt->add_ref();
    entry->created_at_us = now_us();
    if (owner_perms) {
        entry->owner_permissions = *owner_perms;
        entry->owner_standalone = false;
    } else {
        // Registrant was running standalone (nullptr permissions =
        // all-allowed). Mark the entry so the handler runs the same
        // way; do NOT default-construct a restrictive snapshot.
        entry->owner_standalone = true;
    }

    ServiceHandle handle = entry->handle;
    std::string name_for_audit = name;
    std::string sid_for_audit  = entry->owner_session_id;
    {
        std::lock_guard<std::mutex> lock(services_mu_);
        // Global registration cap (SM8): bound shared-registry growth so a
        // services_register loop can't exhaust memory across sessions.
        if (services_.size() >= kMaxServices) return 0;
        if (services_.contains(name)) return 0;  // duplicate
        handle_to_name_[handle] = name;
        services_[std::move(name)] = std::move(entry);
    }

    audit(kAuditRegistered, name_for_audit, "session=" + sid_for_audit);
    return handle;
}

bool ServiceManager::unregister_handler(ServiceHandle handle) {
    std::string name;
    bool detached = false;
    {
        std::lock_guard<std::mutex> lock(services_mu_);
        auto it = handle_to_name_.find(handle);
        if (it == handle_to_name_.end()) return false;
        name = it->second;
        handle_to_name_.erase(it);

        auto sit = services_.find(name);
        if (sit == services_.end()) return false;  // shouldn't happen
        detached = sit->second && sit->second->detached;
        // Just drop the registry's shared_ptr. If a dispatch is in flight
        // it holds its own shared_ptr copy, so the entry (and its xt ref,
        // released by ~ServiceEntry) stays alive until that dispatch
        // returns — this is the SM1 use-after-free fix.
        services_.erase(sit);
    }

    // Cascade-clean the routes/taps this service installed (RouteOwner::
    // Service). A detached service already orphaned its routes to Process
    // at detach time, so we skip the reap and let them outlive us. Done
    // outside services_mu_ so we don't hold it across the channel mutex.
    if (!detached && channels_) {
        for (const auto& h : channels_->routes_for_service(handle)) {
            channels_->remove_route(h, nullptr);
        }
    }

    audit(kAuditUnregistered, name, "");
    return true;
}

std::vector<std::string> ServiceManager::service_names() const {
    std::lock_guard<std::mutex> lock(services_mu_);
    std::vector<std::string> out;
    out.reserve(services_.size());
    for (const auto& [name, _] : services_) out.push_back(name);
    return out;
}

bool ServiceManager::has_service(const std::string& name) const {
    std::lock_guard<std::mutex> lock(services_mu_);
    return services_.contains(name);
}

bool ServiceManager::stats_for(const std::string& name, EntryStats& out) const {
    std::lock_guard<std::mutex> lock(services_mu_);
    auto it = services_.find(name);
    if (it == services_.end() || !it->second) return false;
    const auto& e = *it->second;
    out.handle = e.handle;
    out.name = e.name;
    out.owner_session_id = e.owner_session_id;
    out.detached = e.detached;
    out.created_at_us = e.created_at_us;
    out.in_flight = e.in_flight.load(std::memory_order_relaxed);
    out.total_handled = e.total_handled.load(std::memory_order_relaxed);
    out.total_failed = e.total_failed.load(std::memory_order_relaxed);
    return true;
}

bool ServiceManager::set_detached(ServiceHandle handle) {
    std::string name_for_audit;
    {
        std::lock_guard<std::mutex> lock(services_mu_);
        auto it = handle_to_name_.find(handle);
        if (it == handle_to_name_.end()) return false;
        auto sit = services_.find(it->second);
        if (sit == services_.end() || !sit->second) return false;
        sit->second->detached = true;
        name_for_audit = it->second;
    }
    // Reparent this service's routes to immortal Process ownership so they
    // survive BOTH a later <unregister> and the registrant session's end —
    // that is what "detached / fleet-wide collector" means. Done outside
    // services_mu_ to keep it off the channel mutex path.
    if (channels_) {
        channels_->orphan_service_routes(handle);
    }
    audit(kAuditDetached, name_for_audit, "");
    return true;
}

// --- Drain thread ----------------------------------------------------------

void ServiceManager::start_drain_thread() {
    // Subscribe wildcard via the channel service. Build our own
    // subject so the drain thread can pop_wait directly (mirroring
    // ChannelService::observe but without the HeapObservable wrapper,
    // which is a TIL-side construct).
    wildcard_subject_ = std::make_shared<etil::manifold::ChannelSubject>();
    etil::manifold::RouteSpec spec;
    spec.channel_pattern = kWildcardPattern;
    spec.sink = etil::manifold::make_subject_sink(wildcard_subject_);
    spec.delivery_mode = etil::manifold::DeliveryMode::Inline;
    auto handle = channels_->add_route(std::move(spec), /*principal=*/nullptr);
    if (!handle.valid()) {
        if (log()) log()->error("ServiceManager: failed to install wildcard subscription on {}",
                                kWildcardPattern);
        wildcard_subject_.reset();
        return;
    }
    wildcard_subject_->set_cleanup(channels_->weak_from_this(), handle);

    drain_thread_ = std::thread([this] { drain_loop(); });
}

void ServiceManager::stop_drain_thread() {
    if (!drain_thread_.joinable()) return;
    stop_flag_.store(true, std::memory_order_relaxed);
    if (wildcard_subject_) wildcard_subject_->close();
    drain_thread_.join();
    // Subject's destructor (when wildcard_subject_ goes out of scope on
    // ~ServiceManager) removes the wildcard route.
}

void ServiceManager::drain_loop() {
    while (!stop_flag_.load(std::memory_order_relaxed)) {
        etil::manifold::Message msg;
        if (!wildcard_subject_->pop_wait(msg, /*wait_ms=*/100)) {
            if (wildcard_subject_->is_closed()) break;
            continue;  // idle timeout — spin around stop_flag check
        }
        ServiceRequest req = decode_request(std::move(msg));
        dispatch_one(std::move(req));
    }
}

// --- Dispatch --------------------------------------------------------------

std::string ServiceManager::parse_service_name(const std::string& channel) {
    constexpr size_t prefix_len = sizeof("etil.service.") - 1;
    constexpr size_t suffix_len = sizeof(".req") - 1;
    if (channel.size() <= prefix_len + suffix_len) return {};
    if (channel.compare(0, prefix_len, kServicePrefix) != 0) return {};
    if (channel.compare(channel.size() - suffix_len, suffix_len, kServiceSuffix) != 0) return {};
    return channel.substr(prefix_len, channel.size() - prefix_len - suffix_len);
}

ServiceRequest ServiceManager::decode_request(etil::manifold::Message msg) {
    ServiceRequest req;
    req.service_name = parse_service_name(msg.channel);
    auto get_tag = [&](const char* k) -> std::string {
        auto it = msg.tags.find(k);
        return (it != msg.tags.end()) ? it->second : std::string{};
    };
    req.request_id        = get_tag(kTagRequestId);
    req.reply_channel     = get_tag(kTagReplyChannel);
    req.caller_session_id = get_tag(kTagCallerSession);

    // call_chain is encoded as `name@session;name@session;...`
    // (semicolon-separated entries, '@' between name and session).
    std::string chain_str = get_tag(kTagCallChain);
    size_t pos = 0;
    while (pos < chain_str.size()) {
        size_t end = chain_str.find(';', pos);
        if (end == std::string::npos) end = chain_str.size();
        std::string entry = chain_str.substr(pos, end - pos);
        size_t at = entry.find('@');
        if (at != std::string::npos) {
            req.call_chain.emplace_back(entry.substr(0, at), entry.substr(at + 1));
        } else if (!entry.empty()) {
            req.call_chain.emplace_back(entry, std::string{});
        }
        pos = end + 1;
    }

    req.msg = std::move(msg);
    return req;
}

bool ServiceManager::dispatch_one(ServiceRequest req) {
    if (req.service_name.empty()) {
        audit(kAuditMalformed, "", "channel=" + req.msg.channel);
        return false;
    }

    // Cycle check — does this service already appear in the inbound chain?
    for (const auto& [name, _] : req.call_chain) {
        if (name == req.service_name) {
            audit(kAuditCycle, req.service_name,
                  "request_id=" + req.request_id + " caller=" + req.caller_session_id);
            return false;
        }
    }

    // Take a shared_ptr copy of the entry under services_mu_ and hold it
    // across the whole invocation. A concurrent unregister/teardown only
    // drops the registry's ref, so the entry — and the handler xt it owns
    // — cannot be freed while we're running it (SM1).
    std::shared_ptr<ServiceEntry> entry;
    {
        std::lock_guard<std::mutex> lock(services_mu_);
        auto it = services_.find(req.service_name);
        if (it == services_.end() || !it->second) {
            audit(kAuditUnknown, req.service_name,
                  "request_id=" + req.request_id);
            return false;
        }
        entry = it->second;
        // Bump in_flight under services_mu_ so unregister can't race
        // with a concurrent dispatch_one.
        entry->in_flight.fetch_add(1, std::memory_order_relaxed);
        // Optimistic total_handled bump (release ordering): we want
        // `<stats> total_handled` queried by a caller that has just
        // observed the reply to already see the increment, even on
        // the async path where the drain thread runs the handler.
        // Without this, total_handled trails reply visibility — the
        // handler publishes its reply *inside* invoke_handler, so by
        // the time the caller's pop_wait wakes there's a race
        // window where total_handled is still its prior value.
        // On handler failure (ok==false) we roll this back below
        // and bump total_failed instead.
        entry->total_handled.fetch_add(1, std::memory_order_release);
    }

    bool ok = false;
    try {
        std::lock_guard<std::recursive_mutex> blk(bundle_mu_);
        ok = invoke_handler(*entry, req);
    } catch (const std::exception& e) {
        if (log()) log()->error("ServiceManager: handler '{}' threw: {}",
                                req.service_name, e.what());
        ok = false;
    } catch (...) {
        if (log()) log()->error("ServiceManager: handler '{}' threw unknown exception",
                                req.service_name);
        ok = false;
    }

    entry->in_flight.fetch_sub(1, std::memory_order_relaxed);
    if (ok) {
        // total_handled already incremented above.
        audit(kAuditCalled, req.service_name,
              "request_id=" + req.request_id + " caller=" + req.caller_session_id);
    } else {
        // Roll back the optimistic total_handled bump and record the
        // failure on the dedicated counter.
        entry->total_handled.fetch_sub(1, std::memory_order_relaxed);
        entry->total_failed.fetch_add(1, std::memory_order_relaxed);
        audit(kAuditFailed, req.service_name,
              "request_id=" + req.request_id + " caller=" + req.caller_session_id);
    }
    return ok;
}

bool ServiceManager::invoke_handler(const ServiceEntry& entry,
                                    const ServiceRequest& req) {
    auto& ctx = bundle_->interp->context();

    // SM4 mitigation: bound handler execution with an instruction budget
    // and a wall-clock deadline (enforced by ExecutionContext::tick), so a
    // compute-bound or infinite-loop handler cannot hold bundle_mu_ — and
    // thereby block every other session's <call>/<evaluate> — forever.
    // Applied only at the outermost handler frame; a nested inline
    // handler-calls-handler frame inherits the outer budget/deadline so
    // resetting it here can't disarm the parent's limit. This is a bound
    // on runaway CPU, not full isolation: a handler that blocks in a
    // native sleep never calls tick(). Off-lock per-service workers with a
    // hard watchdog remain future work (502F §DoS).
    const bool top_level_handler = (current_request() == nullptr);
    if (top_level_handler) {
        ctx.set_limits(kHandlerInstructionBudget, /*stack_depth=*/SIZE_MAX,
                       kHandlerMaxCallDepth, kHandlerTimeoutSeconds);
    }
    struct LimitsGuard {
        etil::core::ExecutionContext* ctx;
        bool active;
        ~LimitsGuard() { if (active) ctx->reset_limits(); }
    } limits_guard{&ctx, top_level_handler};

    // RAII swap: capture incoming state, install owner state, restore
    // unconditionally (including on exception unwind from execute_xt).
    struct CtxStateGuard {
        etil::core::ExecutionContext* ctx;
        const etil::mcp::RolePermissions* prev_perms;
        std::string prev_sid;
        uint64_t prev_route_owner;
        CtxStateGuard(etil::core::ExecutionContext* c)
            : ctx(c), prev_perms(c->permissions()), prev_sid(c->session_id()),
              prev_route_owner(c->route_owner_service()) {}
        ~CtxStateGuard() {
            ctx->set_route_owner_service(prev_route_owner);
            ctx->set_session_id(std::move(prev_sid));
            ctx->set_permissions(prev_perms);
        }
    } state_guard(&ctx);

    // Standalone registrant → handler runs in standalone mode
    // (nullptr permissions, all-allowed). Otherwise install the
    // captured snapshot.
    ctx.set_permissions(entry.owner_standalone ? nullptr
                                               : &entry.owner_permissions);
    ctx.set_session_id(entry.owner_session_id);
    // Routes/taps the handler installs are owned by THIS service, so they
    // cascade-clean on <unregister> (unless detached) rather than leaking
    // as immortal Process routes. Nested handler-calls-handler restores the
    // outer service's handle via prev_route_owner on unwind.
    ctx.set_route_owner_service(entry.handle);
    CurrentRequestGuard req_guard(&req);

    // Decode the request payload (JSON string) into a HeapMap and push
    // it onto the bundle's data stack. Handlers have stack effect
    // ( args-map -- ); they consume the map and ultimately publish a
    // result via <reply>. Phase 4 does not push a request-id; <reply>
    // pulls it from the thread-local current_request().
    // Baseline stack depth BEFORE we push this handler's args. On return
    // the drain guard unwinds only down to here, so a nested inline
    // handler-calls-handler chain never releases the outer handler's
    // in-progress operands (SM5).
    const size_t stack_baseline = ctx.data_stack().size();

    etil::core::HeapMap* args = nullptr;
    if (const auto* str = std::any_cast<std::string>(&req.msg.payload)) {
        try {
            auto j = nlohmann::json::parse(*str);
            if (j.is_object()) {
                args = etil::core::json_to_heap_map(j);
            }
        } catch (const nlohmann::json::parse_error&) {
            // Fall through to empty-map fallback below — handler still
            // gets a well-formed args slot so the conventional
            // ( args-map -- ) effect holds.
        }
    }
    if (!args) args = new etil::core::HeapMap();
    ctx.data_stack().push(etil::core::Value::from(args));

    // RAII drain: whatever execute_xt does (return or throw), the
    // bundle's stack is emptied before we leave so successive calls
    // don't see leftovers (and ASan doesn't flag the args we just
    // pushed). A clean handler ends in <reply> which consumes both
    // its inputs; a sloppy one we forgive but log.
    struct StackDrainGuard {
        etil::core::ExecutionContext* ctx;
        const std::string* svc_name;
        size_t baseline;
        ~StackDrainGuard() {
            auto& stk = ctx->data_stack();
            if (stk.size() <= baseline) return;
            size_t leftover = stk.size() - baseline;
            if (log()) {
                log()->warn("ServiceManager: handler '{}' left {} item(s) on "
                            "the bundle stack; draining to keep state clean",
                            *svc_name, leftover);
            }
            while (stk.size() > baseline) {
                auto v = stk.pop();
                if (!v) break;
                etil::core::value_release(*v);
            }
        }
    } drain_guard{&ctx, &entry.name, stack_baseline};

    return etil::core::execute_xt(entry.handler_xt, ctx);
}

bool ServiceManager::dispatch_inline(etil::manifold::Message msg) {
    return dispatch_one(decode_request(std::move(msg)));
}

// --- Audit -----------------------------------------------------------------

void ServiceManager::audit(const std::string& channel,
                           const std::string& service_name,
                           const std::string& detail) {
    if (!channels_) return;
    etil::manifold::Message m;
    m.channel = channel;
    std::string payload = service_name;
    if (!detail.empty()) {
        if (!payload.empty()) payload += " ";
        payload += detail;
    }
    m.payload = std::move(payload);
    m.payload_type = std::type_index(typeid(std::string));
    if (!service_name.empty()) {
        m.tags["service-name"] = service_name;
    }
    channels_->publish(std::move(m));
}

} // namespace etil::services
