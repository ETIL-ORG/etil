// Copyright (c) 2026 Mark Deazley. All rights reserved.
// SPDX-License-Identifier: BSD-3-Clause
//
// Phase 5 (v2.16.6) of 20260502G — verify the TIL surface for cross-
// session services: <register>, <unregister>, <call>, <reply>.
//
// The fixture builds two synthetic ExecutionContexts ("sessionA" and
// "sessionB") sharing one ChannelService + one ServiceManager. A
// handler defined via <evaluate> in the services-bundle is registered
// from sessionA; sessionB calls it via <call>; the handler runs on
// the manager's drain thread and replies; sessionB receives the
// result. RBAC failure paths and ownership enforcement are exercised
// in separate cases.

#include "etil/core/dictionary.hpp"
#include "etil/core/execution_context.hpp"
#include "etil/core/heap_array.hpp"
#include "etil/core/heap_map.hpp"
#include "etil/core/heap_object.hpp"
#include "etil/core/heap_observable.hpp"
#include "etil/core/heap_string.hpp"
#include "etil/core/interpreter.hpp"
#include "etil/core/interpreter_bootstrap.hpp"
#include "etil/core/pipeline_wait.hpp"
#include "etil/core/value_helpers.hpp"
#include "etil/core/word_impl.hpp"
#include "etil/manifold/service.hpp"
#include "etil/manifold/message.hpp"
#include "etil/mcp/role_permissions.hpp"
#include "etil/services/service_manager.hpp"
#include "etil/services/service_primitives.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdio>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <typeindex>

namespace {

using etil::core::ExecutionContext;
using etil::core::HeapArray;
using etil::core::HeapMap;
using etil::core::HeapObservable;
using etil::core::HeapString;
using etil::core::Value;
using etil::core::WordImpl;
using etil::services::ServiceHandle;
using etil::services::ServiceManager;
using etil::services::prim_svc_call;
using etil::services::prim_svc_call_async;
using etil::services::prim_svc_detach;
using etil::services::prim_svc_evaluate;
using etil::services::prim_svc_list;
using etil::services::prim_svc_register;
using etil::services::prim_svc_reply;
using etil::services::prim_svc_stats;
using etil::services::prim_svc_tick;
using etil::services::prim_svc_unregister;

// Per-session bundle + ctx wiring. Each "session" gets its own
// InterpreterBundle (matching the production session model) but they
// share the channel service + service manager.
struct Session {
    std::ostringstream out, err;
    std::unique_ptr<etil::core::InterpreterBundle> bundle;
    etil::mcp::RolePermissions perms;
    std::string id;

    Session(std::shared_ptr<etil::manifold::ChannelService> svc,
            ServiceManager* mgr, std::string sid) : id(std::move(sid)) {
        bundle = etil::core::bootstrap_interpreter(
            etil::core::BootstrapMode::Mcp, out, err, /*startup_files=*/{});
        auto& c = bundle->interp->context();
        c.set_channels(svc.get());
        c.set_services(mgr);
        c.set_session_id(id);
        c.set_permissions(&perms);
    }

    ExecutionContext& ctx() { return bundle->interp->context(); }

    void grant_all_services(const std::string& call_pattern = "**") {
        perms.services_enabled  = true;
        perms.services_register = true;
        perms.services_detach   = true;
        etil::mcp::ServiceGrant g;
        g.pattern = call_pattern;
        g.effect = etil::mcp::ServiceGrant::Effect::Allow;
        perms.services_call_grants.push_back(g);
    }

    void push_str(std::string_view sv) {
        ctx().data_stack().push(Value::from(HeapString::create(sv)));
    }

    HeapMap* pop_map() { return etil::core::pop_map(ctx()); }
};

class ServiceTilTest : public ::testing::Test {
protected:
    void SetUp() override {
        channels_ = etil::manifold::make_default_channel_service();
        manager_ = std::make_unique<ServiceManager>(
            channels_.get(), &bundle_out_, &bundle_err_);
    }

    std::ostringstream bundle_out_, bundle_err_;

    // Compile a handler definition into the services-bundle and
    // return its xt (with one ref the caller owns).
    WordImpl* define_in_services(const std::string& source,
                                 const std::string& word_name,
                                 Session& definer) {
        // <evaluate> in the definer's session compiles into the
        // shared services-bundle dict.
        definer.push_str(source);
        EXPECT_TRUE(prim_svc_evaluate(definer.ctx()));

        definer.push_str(word_name);
        EXPECT_TRUE(prim_svc_tick(definer.ctx()));
        auto flag = definer.ctx().data_stack().pop();
        EXPECT_TRUE(flag.has_value());
        EXPECT_EQ(flag->type, Value::Type::Boolean);
        EXPECT_TRUE(flag->as_bool());
        auto xt = definer.ctx().data_stack().pop();
        EXPECT_TRUE(xt.has_value());
        EXPECT_EQ(xt->type, Value::Type::Xt);
        return static_cast<WordImpl*>(xt->as_ptr);
    }

    // Register a minimal file-sink collector under `name` (handler ops:
    // file-on{path} / anything-else = no-op), tapping etil.evolution.**.
    // Returns the ServiceHandle (0 on failure) so tests can query the
    // ChannelService cascade indices. `vp` is a unique var/word prefix so
    // multiple collectors coexist in the shared bundle.
    etil::services::ServiceHandle register_file_collector(
            const std::string& name, const std::string& vp, Session& definer) {
        const std::string src =
            ": variable create 0 , ;\n"
            "variable " + vp + "-h\n"
            ": " + vp + "-off " + vp + "-h @ dup 0= if drop else "
                "channel-route-remove 0 " + vp + "-h ! then ;\n"
            ": " + vp + "-on " + vp + "-off s\" etil.evolution.**\" "
                "channel-tap-file dup 0= if drop else " + vp + "-h ! then ;\n"
            ": " + vp + "-handler dup s\" op\" map-get s\" file-on\" s= if "
                "s\" path\" map-get " + vp + "-on else drop then\n"
            "  map-new s\" ok\" true map-set s\" \" swap <reply> ;\n";
        auto* xt = define_in_services(src, vp + "-handler", definer);
        definer.push_str(name);
        definer.ctx().data_stack().push(Value::from_xt(xt));
        if (!prim_svc_register(definer.ctx())) return 0;
        auto h = definer.ctx().data_stack().pop();
        if (!h || h->type != Value::Type::Integer) return 0;
        return static_cast<etil::services::ServiceHandle>(h->as_int);
    }

    // Invoke a collector op on `caller`. Returns the reply map (or nullptr).
    HeapMap* call_op(Session& caller, const std::string& name,
                     const std::string& op, const std::string& path = "") {
        auto* args = new HeapMap();
        args->set("op", Value::from(HeapString::create(op)));
        if (!path.empty())
            args->set("path", Value::from(HeapString::create(path)));
        caller.push_str(name);
        caller.ctx().data_stack().push(Value::from(args));
        EXPECT_TRUE(prim_svc_call(caller.ctx()));
        return caller.pop_map();
    }

    // Publish one evolution event and flush; returns nothing.
    void publish_evolution(const std::string& channel,
                           const std::string& payload) {
        etil::manifold::Message m;
        m.channel = channel;
        m.payload = payload;
        m.payload_type = std::type_index(typeid(std::string));
        channels_->publish(std::move(m));
        channels_->flush_for_tests();
    }

    static std::string slurp(const std::string& path) {
        std::ifstream ifs(path);
        if (!ifs.is_open()) return {};
        return std::string((std::istreambuf_iterator<char>(ifs)),
                           std::istreambuf_iterator<char>());
    }

    // A collector session that holds the full route-admin + evolution grant.
    void grant_collector_perms(Session& s) {
        s.grant_all_services();
        s.perms.channels_enabled = true;
        s.perms.channels_route_admin = true;
        etil::manifold::ChannelGrant g;
        g.pattern = "etil.evolution.**";
        g.actions = etil::manifold::ChannelAction::Route |
                    etil::manifold::ChannelAction::Read;
        g.effect = etil::manifold::ChannelGrant::Effect::Allow;
        s.perms.channel_grants.push_back(g);
    }

    std::shared_ptr<etil::manifold::ChannelService> channels_;
    std::unique_ptr<ServiceManager> manager_;
};

// End-to-end: A defines + registers a handler; B calls it; round-trip.
TEST_F(ServiceTilTest, RoundTripBetweenTwoSessions) {
    Session A(channels_, manager_.get(), "session-A");
    Session B(channels_, manager_.get(), "session-B");
    A.grant_all_services();
    B.grant_all_services();

    // Handler reads `n` from args, writes `result` = n+1 to a fresh
    // map, then <reply>s. Empty request-id is the v1 placeholder.
    // TIL note: only `#` line comments are accepted (no parens), so
    // the stack-effect annotations are left out of the source body.
    auto* xt = define_in_services(
        ": svc-inc-handler\n"
        "  s\" n\" map-get        # ( val )  41\n"
        "  1 +                    # ( 42 )\n"
        "  map-new swap           # ( result-map 42 )\n"
        "  s\" result\" swap      # ( result-map \"result\" 42 )\n"
        "  map-set                # ( result-map )\n"
        "  s\" \" swap            # ( \"\" result-map )\n"
        "  <reply>                # ( )\n"
        ";\n",
        "svc-inc-handler", A);

    // <register> consumes the xt's ref taken by <'>.
    A.push_str("svc.inc");
    A.ctx().data_stack().push(Value::from_xt(xt));
    ASSERT_TRUE(prim_svc_register(A.ctx()));
    auto handle = A.ctx().data_stack().pop();
    ASSERT_TRUE(handle.has_value());
    ASSERT_EQ(handle->type, Value::Type::Integer);

    // B builds args-map { "n": 41 } and <call>s.
    auto* args = new HeapMap();
    args->set("n", Value(int64_t(41)));
    B.push_str("svc.inc");
    B.ctx().data_stack().push(Value::from(args));

    // Bound the test on a 2s deadline so a regression doesn't hang CI.
    etil::core::set_pipeline_wait_timeout_seconds(2.0);
    ASSERT_TRUE(prim_svc_call(B.ctx()));

    auto* result = B.pop_map();
    ASSERT_NE(result, nullptr);
    if (result->has("error")) {
        Value err_v;
        result->get("error", err_v);
        std::string err_str = (err_v.type == Value::Type::String && err_v.as_ptr)
            ? std::string(err_v.as_string()->view()) : "<non-string>";
        etil::core::value_release(err_v);
        ADD_FAILURE() << "unexpected error in result map: " << err_str
                      << "\n  bundle_err: " << bundle_err_.str()
                      << "\n  bundle_out: " << bundle_out_.str()
                      << "\n  A.err: " << A.err.str()
                      << "\n  B.err: " << B.err.str();
    }
    Value v;
    ASSERT_TRUE(result->get("result", v));
    EXPECT_EQ(v.type, Value::Type::Integer);
    EXPECT_EQ(v.as_int, 42);
    etil::core::value_release(v);
    result->release();

    // Cleanup.
    A.ctx().data_stack().push(*handle);
    EXPECT_TRUE(prim_svc_unregister(A.ctx()));
    etil::core::set_pipeline_wait_timeout_seconds(30.0);
}

// <call> on an unknown service returns immediately with an error
// map. With Phase 7's inline-dispatch fast path the failure mode is
// "handler-failed" (dispatch_inline saw no entry) rather than the
// "timeout" the async/queued path would have produced.
TEST_F(ServiceTilTest, CallWithoutHandlerReturnsError) {
    Session A(channels_, manager_.get(), "session-A");
    A.grant_all_services();

    auto* args = new HeapMap();
    A.push_str("svc.nonexistent");
    A.ctx().data_stack().push(Value::from(args));

    auto t0 = std::chrono::steady_clock::now();
    ASSERT_TRUE(prim_svc_call(A.ctx()));
    auto elapsed = std::chrono::steady_clock::now() - t0;

    // Inline dispatch returns immediately on miss — no waiting on
    // the deadline. Bound generously so a slow CI machine doesn't
    // flake.
    EXPECT_LT(elapsed, std::chrono::seconds(1));

    auto* result = A.pop_map();
    ASSERT_NE(result, nullptr);
    Value err;
    ASSERT_TRUE(result->get("error", err));
    ASSERT_EQ(err.type, Value::Type::String);
    EXPECT_EQ(std::string(err.as_string()->view()), "handler-failed");
    etil::core::value_release(err);
    result->release();
}

// services_enabled=false denies <register>.
TEST_F(ServiceTilTest, RegisterDeniedWhenServicesDisabled) {
    Session A(channels_, manager_.get(), "session-A");
    // Enable services for the define step; flip back off below before
    // attempting <register>. <evaluate> + <'> both require
    // services_enabled (Phase 3) so we can't just leave it off.
    A.grant_all_services();

    auto* xt = define_in_services(": svc-noop drop ;", "svc-noop", A);
    A.perms.services_enabled = false;
    A.perms.services_register = false;

    A.push_str("svc.noop");
    A.ctx().data_stack().push(Value::from_xt(xt));
    EXPECT_FALSE(prim_svc_register(A.ctx()));
    EXPECT_NE(A.err.str().find("services_enabled"), std::string::npos);

    // Stack drained on failure (<register> popped both).
    EXPECT_EQ(A.ctx().data_stack().size(), 0u);
}

// services_enabled=true but services_register=false denies <register>.
TEST_F(ServiceTilTest, RegisterDeniedWithoutServicesRegister) {
    Session A(channels_, manager_.get(), "session-A");
    A.grant_all_services();
    auto* xt = define_in_services(": svc-noop2 drop ;", "svc-noop2", A);
    // Now disable register specifically.
    A.perms.services_register = false;

    A.push_str("svc.noop2");
    A.ctx().data_stack().push(Value::from_xt(xt));
    EXPECT_FALSE(prim_svc_register(A.ctx()));
    EXPECT_NE(A.err.str().find("services_register"), std::string::npos);
}

// <call> rejected when no services_call_grants pattern matches.
TEST_F(ServiceTilTest, CallDeniedByGrantPattern) {
    Session A(channels_, manager_.get(), "session-A");
    A.perms.services_enabled = true;
    // No grants — every name is denied.

    auto* args = new HeapMap();
    A.push_str("anything");
    A.ctx().data_stack().push(Value::from(args));
    EXPECT_FALSE(prim_svc_call(A.ctx()));
    EXPECT_NE(A.err.str().find("no services_call_grants"), std::string::npos);
}

// <call> rejected by an explicit Deny on the most-specific match.
TEST_F(ServiceTilTest, CallDeniedByExplicitDeny) {
    Session A(channels_, manager_.get(), "session-A");
    A.perms.services_enabled = true;
    etil::mcp::ServiceGrant allow;
    allow.pattern = "svc.**";
    allow.effect = etil::mcp::ServiceGrant::Effect::Allow;
    etil::mcp::ServiceGrant deny;
    deny.pattern = "svc.secret";
    deny.effect = etil::mcp::ServiceGrant::Effect::Deny;
    A.perms.services_call_grants = {allow, deny};

    auto* args = new HeapMap();
    A.push_str("svc.secret");
    A.ctx().data_stack().push(Value::from(args));
    EXPECT_FALSE(prim_svc_call(A.ctx()));
    EXPECT_NE(A.err.str().find("explicit deny"), std::string::npos);
}

// <unregister> from a non-owner session without services_admin is
// rejected.
TEST_F(ServiceTilTest, UnregisterRejectsNonOwner) {
    Session A(channels_, manager_.get(), "session-A");
    Session B(channels_, manager_.get(), "session-B");
    A.grant_all_services();
    B.perms.services_enabled = true;
    B.perms.services_admin = false;

    auto* xt = define_in_services(": svc-x drop ;", "svc-x", A);
    A.push_str("svc.X");
    A.ctx().data_stack().push(Value::from_xt(xt));
    ASSERT_TRUE(prim_svc_register(A.ctx()));
    auto handle = A.ctx().data_stack().pop();
    ASSERT_TRUE(handle.has_value());

    // B (non-owner, no admin) attempts to unregister.
    B.ctx().data_stack().push(*handle);
    EXPECT_FALSE(prim_svc_unregister(B.ctx()));
    EXPECT_NE(B.err.str().find("only the registrant"), std::string::npos);

    // Owner can still unregister.
    A.ctx().data_stack().push(*handle);
    EXPECT_TRUE(prim_svc_unregister(A.ctx()));
}

// services_admin override: B can unregister A's service.
TEST_F(ServiceTilTest, UnregisterAdminOverride) {
    Session A(channels_, manager_.get(), "session-A");
    Session B(channels_, manager_.get(), "session-B");
    A.grant_all_services();
    B.perms.services_enabled = true;
    B.perms.services_admin = true;

    auto* xt = define_in_services(": svc-x2 drop ;", "svc-x2", A);
    A.push_str("svc.X2");
    A.ctx().data_stack().push(Value::from_xt(xt));
    ASSERT_TRUE(prim_svc_register(A.ctx()));
    auto handle = A.ctx().data_stack().pop();

    B.ctx().data_stack().push(*handle);
    EXPECT_TRUE(prim_svc_unregister(B.ctx()));
}

// <reply> outside a handler context errors cleanly without leaking
// the result map.
TEST_F(ServiceTilTest, ReplyOutsideHandlerContextErrors) {
    Session A(channels_, manager_.get(), "session-A");
    A.perms.services_enabled = true;

    auto* result = new HeapMap();
    A.push_str("");                                  // request-id
    A.ctx().data_stack().push(Value::from(result));
    EXPECT_FALSE(prim_svc_reply(A.ctx()));
    EXPECT_NE(A.err.str().find("not in a service handler"), std::string::npos);
    EXPECT_EQ(A.ctx().data_stack().size(), 0u);
}

// Duplicate <register> rejected with an actionable diagnostic.
TEST_F(ServiceTilTest, RegisterDuplicateRejected) {
    Session A(channels_, manager_.get(), "session-A");
    A.grant_all_services();

    auto* xt1 = define_in_services(": svc-dup drop ;", "svc-dup", A);
    A.push_str("svc.dup");
    A.ctx().data_stack().push(Value::from_xt(xt1));
    ASSERT_TRUE(prim_svc_register(A.ctx()));
    auto handle = A.ctx().data_stack().pop();

    // Second register with same name — different xt would also fail,
    // but we reuse for brevity. The xt must be re-add_ref'd before
    // we push it (the previous push consumed our pop ref).
    xt1->add_ref();
    A.push_str("svc.dup");
    A.ctx().data_stack().push(Value::from_xt(xt1));
    EXPECT_FALSE(prim_svc_register(A.ctx()));
    EXPECT_NE(A.err.str().find("already registered"), std::string::npos);

    A.ctx().data_stack().push(*handle);
    EXPECT_TRUE(prim_svc_unregister(A.ctx()));
}

// --- Phase 6 (v2.16.7) — <call-async> / <detach> / <list> / <stats> ----

// <call-async> returns (request-id, reply-obs); the obs delivers the
// reply once the handler runs.
TEST_F(ServiceTilTest, CallAsyncDeliversReplyViaObservable) {
    Session A(channels_, manager_.get(), "session-A");
    Session B(channels_, manager_.get(), "session-B");
    A.grant_all_services();
    B.grant_all_services();

    auto* xt = define_in_services(
        ": svc-async-handler s\" k\" map-get 100 + map-new swap "
        "s\" out\" swap map-set s\" \" swap <reply> ;",
        "svc-async-handler", A);
    A.push_str("svc.async");
    A.ctx().data_stack().push(Value::from_xt(xt));
    ASSERT_TRUE(prim_svc_register(A.ctx()));
    auto handle = A.ctx().data_stack().pop();

    // <call-async>: ( name args -- request-id reply-obs )
    auto* args = new HeapMap();
    args->set("k", Value(int64_t(7)));
    B.push_str("svc.async");
    B.ctx().data_stack().push(Value::from(args));
    ASSERT_TRUE(prim_svc_call_async(B.ctx()));

    // TOS: reply-obs (Observable). TOS-1: request-id (String).
    auto obs_v = B.ctx().data_stack().pop();
    ASSERT_TRUE(obs_v.has_value());
    ASSERT_EQ(obs_v->type, Value::Type::Observable);
    auto* obs = obs_v->as_observable();
    EXPECT_EQ(obs->obs_kind(), HeapObservable::Kind::ChannelSubscription);

    auto rid_v = B.ctx().data_stack().pop();
    ASSERT_TRUE(rid_v.has_value());
    ASSERT_EQ(rid_v->type, Value::Type::String);
    EXPECT_FALSE(std::string(rid_v->as_string()->view()).empty());
    rid_v->release();

    // Drain one message from the subject directly (no need to spin
    // through obs-subscribe in the unit test). The subject pointer
    // sits in the observable's param_; rather than poke into that,
    // we round-trip via the channel by polling for delivery via the
    // manager. The handler should fire on the drain thread within
    // ~100ms; bound the wait at 2s.
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    bool got = false;
    while (std::chrono::steady_clock::now() < deadline) {
        ServiceManager::EntryStats st{};
        if (manager_->stats_for("svc.async", st) && st.total_handled >= 1) {
            got = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    EXPECT_TRUE(got) << "handler did not fire on drain thread within 2s";

    // Release the observable (auto-removes the reply route).
    obs->release();

    // Cleanup.
    A.ctx().data_stack().push(*handle);
    EXPECT_TRUE(prim_svc_unregister(A.ctx()));
}

// <detach> flips the entry flag and is owner/admin-gated.
TEST_F(ServiceTilTest, DetachFlipsFlag) {
    Session A(channels_, manager_.get(), "session-A");
    A.grant_all_services();
    auto* xt = define_in_services(": svc-detach drop ;", "svc-detach", A);
    A.push_str("svc.detach");
    A.ctx().data_stack().push(Value::from_xt(xt));
    ASSERT_TRUE(prim_svc_register(A.ctx()));
    auto handle = A.ctx().data_stack().pop();
    ASSERT_TRUE(handle.has_value());

    ServiceManager::EntryStats before{};
    ASSERT_TRUE(manager_->stats_for("svc.detach", before));
    EXPECT_FALSE(before.detached);

    A.ctx().data_stack().push(*handle);
    EXPECT_TRUE(prim_svc_detach(A.ctx()));

    ServiceManager::EntryStats after{};
    ASSERT_TRUE(manager_->stats_for("svc.detach", after));
    EXPECT_TRUE(after.detached);

    A.ctx().data_stack().push(*handle);
    EXPECT_TRUE(prim_svc_unregister(A.ctx()));
}

// <detach> from a non-owner without services_admin is rejected.
TEST_F(ServiceTilTest, DetachRejectsNonOwner) {
    Session A(channels_, manager_.get(), "session-A");
    Session B(channels_, manager_.get(), "session-B");
    A.grant_all_services();
    B.perms.services_enabled = true;
    B.perms.services_admin = false;
    // B holds the detach capability but is not the owner, so the request
    // must be rejected by the owner check (not the capability gate).
    B.perms.services_detach = true;

    auto* xt = define_in_services(": svc-d2 drop ;", "svc-d2", A);
    A.push_str("svc.d2");
    A.ctx().data_stack().push(Value::from_xt(xt));
    ASSERT_TRUE(prim_svc_register(A.ctx()));
    auto handle = A.ctx().data_stack().pop();

    B.ctx().data_stack().push(*handle);
    EXPECT_FALSE(prim_svc_detach(B.ctx()));
    EXPECT_NE(B.err.str().find("only the registrant"), std::string::npos);

    A.ctx().data_stack().push(*handle);
    EXPECT_TRUE(prim_svc_unregister(A.ctx()));
}

// <detach> with services_admin from a non-owner is allowed.
TEST_F(ServiceTilTest, DetachAdminOverride) {
    Session A(channels_, manager_.get(), "session-A");
    Session B(channels_, manager_.get(), "session-B");
    A.grant_all_services();
    B.perms.services_enabled = true;
    B.perms.services_admin = true;

    auto* xt = define_in_services(": svc-d3 drop ;", "svc-d3", A);
    A.push_str("svc.d3");
    A.ctx().data_stack().push(Value::from_xt(xt));
    ASSERT_TRUE(prim_svc_register(A.ctx()));
    auto handle = A.ctx().data_stack().pop();

    B.ctx().data_stack().push(*handle);
    EXPECT_TRUE(prim_svc_detach(B.ctx()));

    ServiceManager::EntryStats st{};
    ASSERT_TRUE(manager_->stats_for("svc.d3", st));
    EXPECT_TRUE(st.detached);

    A.ctx().data_stack().push(*handle);
    EXPECT_TRUE(prim_svc_unregister(A.ctx()));
}

// <list> reflects current registrations and their fields.
TEST_F(ServiceTilTest, ListReflectsRegistrations) {
    Session A(channels_, manager_.get(), "session-A");
    A.grant_all_services();

    // Empty registry first.
    EXPECT_TRUE(prim_svc_list(A.ctx()));
    auto v = A.ctx().data_stack().pop();
    ASSERT_TRUE(v.has_value());
    ASSERT_EQ(v->type, Value::Type::Array);
    EXPECT_EQ(v->as_array()->length(), 0u);
    v->release();

    // Register two and list.
    auto* xt1 = define_in_services(": svc-l1 drop ;", "svc-l1", A);
    auto* xt2 = define_in_services(": svc-l2 drop ;", "svc-l2", A);
    A.push_str("svc.l1");
    A.ctx().data_stack().push(Value::from_xt(xt1));
    ASSERT_TRUE(prim_svc_register(A.ctx()));
    auto h1 = A.ctx().data_stack().pop();
    A.push_str("svc.l2");
    A.ctx().data_stack().push(Value::from_xt(xt2));
    ASSERT_TRUE(prim_svc_register(A.ctx()));
    auto h2 = A.ctx().data_stack().pop();

    EXPECT_TRUE(prim_svc_list(A.ctx()));
    auto v2 = A.ctx().data_stack().pop();
    ASSERT_EQ(v2->type, Value::Type::Array);
    auto* arr = v2->as_array();
    ASSERT_EQ(arr->length(), 2u);
    // Build a name set to assert presence (order isn't guaranteed).
    bool seen_l1 = false, seen_l2 = false;
    for (size_t i = 0; i < arr->length(); ++i) {
        Value el;
        ASSERT_TRUE(arr->get(i, el));
        ASSERT_EQ(el.type, Value::Type::Map);
        auto* m = el.as_map();
        Value name_v;
        ASSERT_TRUE(m->get("name", name_v));
        ASSERT_EQ(name_v.type, Value::Type::String);
        std::string name(name_v.as_string()->view());
        if (name == "svc.l1") seen_l1 = true;
        if (name == "svc.l2") seen_l2 = true;
        // Spot-check other fields.
        Value detached_v;
        ASSERT_TRUE(m->get("detached", detached_v));
        EXPECT_EQ(detached_v.type, Value::Type::Boolean);
        EXPECT_FALSE(detached_v.as_bool());
        etil::core::value_release(detached_v);
        Value handled_v;
        ASSERT_TRUE(m->get("total_handled", handled_v));
        EXPECT_EQ(handled_v.type, Value::Type::Integer);
        EXPECT_EQ(handled_v.as_int, 0);
        etil::core::value_release(handled_v);
        etil::core::value_release(name_v);
        etil::core::value_release(el);  // arr->get addref'd this map
    }
    EXPECT_TRUE(seen_l1);
    EXPECT_TRUE(seen_l2);
    v2->release();

    // Cleanup.
    A.ctx().data_stack().push(*h1);
    EXPECT_TRUE(prim_svc_unregister(A.ctx()));
    A.ctx().data_stack().push(*h2);
    EXPECT_TRUE(prim_svc_unregister(A.ctx()));
}

// <stats> on a known service returns the populated map; on miss
// returns an error map.
TEST_F(ServiceTilTest, StatsKnownAndMiss) {
    Session A(channels_, manager_.get(), "session-A");
    A.grant_all_services();

    auto* xt = define_in_services(": svc-st drop ;", "svc-st", A);
    A.push_str("svc.st");
    A.ctx().data_stack().push(Value::from_xt(xt));
    ASSERT_TRUE(prim_svc_register(A.ctx()));
    auto handle = A.ctx().data_stack().pop();

    A.push_str("svc.st");
    EXPECT_TRUE(prim_svc_stats(A.ctx()));
    auto known_v = A.ctx().data_stack().pop();
    ASSERT_TRUE(known_v.has_value());
    ASSERT_EQ(known_v->type, Value::Type::Map);
    auto* km = known_v->as_map();
    EXPECT_FALSE(km->has("error"));
    Value n;
    ASSERT_TRUE(km->get("name", n));
    EXPECT_EQ(std::string(n.as_string()->view()), "svc.st");
    etil::core::value_release(n);
    Value h;
    ASSERT_TRUE(km->get("handle", h));
    EXPECT_EQ(h.type, Value::Type::Integer);
    EXPECT_EQ(h.as_int, handle->as_int);
    etil::core::value_release(h);
    known_v->release();

    A.push_str("svc.does-not-exist");
    EXPECT_TRUE(prim_svc_stats(A.ctx()));
    auto miss_v = A.ctx().data_stack().pop();
    ASSERT_TRUE(miss_v.has_value());
    ASSERT_EQ(miss_v->type, Value::Type::Map);
    auto* mm = miss_v->as_map();
    Value err;
    ASSERT_TRUE(mm->get("error", err));
    ASSERT_EQ(err.type, Value::Type::String);
    EXPECT_EQ(std::string(err.as_string()->view()), "not-found");
    etil::core::value_release(err);
    miss_v->release();

    A.ctx().data_stack().push(*handle);
    EXPECT_TRUE(prim_svc_unregister(A.ctx()));
}

// services_enabled gates <list> and <stats>.
TEST_F(ServiceTilTest, ListAndStatsRequireServicesEnabled) {
    Session A(channels_, manager_.get(), "session-A");
    A.perms.services_enabled = false;

    EXPECT_FALSE(prim_svc_list(A.ctx()));
    EXPECT_NE(A.err.str().find("services_enabled"), std::string::npos);

    A.push_str("any.name");
    EXPECT_FALSE(prim_svc_stats(A.ctx()));
    // Same diagnostic — services_enabled error path.
    EXPECT_EQ(A.ctx().data_stack().size(), 0u);
}

// log.collector service: register a handler that taps etil.evolution.** to a
// file sink, driven by { "op": "file-on"/"file-off", "path": ... } calls, with
// handle state held in the services bundle. Proves the "logging as a service"
// pattern end-to-end: cross-session control + server-wide capture.
TEST_F(ServiceTilTest, LogCollectorFileSink) {
    Session A(channels_, manager_.get(), "session-A");
    A.grant_all_services();
    // The handler taps channels under the registrant's perms, so it needs the
    // channel route-admin capability, the master switch, AND a matching
    // channel grant carrying the Route action on the tapped pattern.
    A.perms.channels_enabled = true;
    A.perms.channels_route_admin = true;
    {
        etil::manifold::ChannelGrant g;
        g.pattern = "etil.evolution.**";
        g.actions = etil::manifold::ChannelAction::Route |
                    etil::manifold::ChannelAction::Read;
        g.effect = etil::manifold::ChannelGrant::Effect::Allow;
        A.perms.channel_grants.push_back(g);
    }

    const std::string path = "/tmp/etil-lc-svc-test.log";
    std::remove(path.c_str());

    // Define the collector into the shared services bundle. `variable` isn't
    // in the bundle (no builtins loaded), but its building blocks create/, are
    // primitives, so we define it first.
    auto* xt = define_in_services(
        ": variable create 0 , ;\n"
        "variable _lc-file-h\n"
        "variable _lc-mq-h\n"
        "variable _lc-pattern\n"
        "s\" etil.evolution.**\" _lc-pattern !\n"
        ": lc-file-off _lc-file-h @ dup 0= if drop else channel-route-remove 0 _lc-file-h ! then ;\n"
        ": lc-file-on lc-file-off _lc-pattern @ channel-tap-file dup 0= if drop else _lc-file-h ! then ;\n"
        ": lc-mq-off _lc-mq-h @ dup 0= if drop else channel-route-remove 0 _lc-mq-h ! then ;\n"
        ": lc-mq-on lc-mq-off _lc-pattern @ channel-tap-nats dup 0= if drop else _lc-mq-h ! then ;\n"
        ": lc-ok map-new s\" ok\" true map-set s\" \" swap <reply> ;\n"
        ": log-collector-handler\n"
        "  dup s\" op\" map-get\n"
        "  dup s\" file-on\"  s= if drop s\" path\" map-get lc-file-on lc-ok else\n"
        "  dup s\" file-off\" s= if drop drop lc-file-off lc-ok else\n"
        "  dup s\" mq-on\"    s= if drop dup s\" url\" map-get swap s\" codec\" map-get lc-mq-on lc-ok else\n"
        "  dup s\" mq-off\"   s= if drop drop lc-mq-off lc-ok else\n"
        "  dup s\" collect\"  s= if drop s\" pattern\" map-get _lc-pattern ! lc-ok else\n"
        "  dup s\" status\"   s= if drop drop\n"
        "    map-new _lc-pattern @ s\" pattern\" swap map-set\n"
        "    _lc-file-h @ s\" file\" swap map-set\n"
        "    _lc-mq-h @ s\" mq\" swap map-set\n"
        "    s\" \" swap <reply> else\n"
        "  drop drop map-new s\" ok\" false map-set s\" error\" s\" unknown-op\" map-set s\" \" swap <reply>\n"
        "  then then then then then then\n"
        ";\n",
        "log-collector-handler", A);

    A.push_str("log.collector");
    A.ctx().data_stack().push(Value::from_xt(xt));
    ASSERT_TRUE(prim_svc_register(A.ctx()));
    ASSERT_TRUE(A.ctx().data_stack().pop().has_value());  // handle

    etil::core::set_pipeline_wait_timeout_seconds(2.0);

    auto call = [&](HeapMap* args) -> HeapMap* {
        A.push_str("log.collector");
        A.ctx().data_stack().push(Value::from(args));
        EXPECT_TRUE(prim_svc_call(A.ctx()));
        return A.pop_map();
    };

    // file-on
    {
        auto* args = new HeapMap();
        args->set("op", Value::from(HeapString::create("file-on")));
        args->set("path", Value::from(HeapString::create(path)));
        auto* r = call(args);
        ASSERT_NE(r, nullptr);
        EXPECT_FALSE(r->has("error")) << "bundle_err: " << bundle_err_.str()
                                      << " A.err: " << A.err.str();
        r->release();
    }

    // Publish an evolution event; the tap should capture it to the file.
    {
        etil::manifold::Message m;
        m.channel = "etil.evolution.substitute";
        m.payload = std::string("mutation: substitute foo->bar");
        m.payload_type = std::type_index(typeid(std::string));
        channels_->publish(std::move(m));
        channels_->flush_for_tests();
    }

    // file-off
    {
        auto* args = new HeapMap();
        args->set("op", Value::from(HeapString::create("file-off")));
        auto* r = call(args);
        ASSERT_NE(r, nullptr);
        EXPECT_FALSE(r->has("error"));
        r->release();
    }

    // The captured file should contain the published event.
    std::ifstream ifs(path);
    ASSERT_TRUE(ifs.is_open()) << "collector file not created: " << path;
    std::string content((std::istreambuf_iterator<char>(ifs)),
                        std::istreambuf_iterator<char>());
    EXPECT_NE(content.find("substitute foo->bar"), std::string::npos)
        << "file did not capture the evolution event; content:\n" << content;
    std::remove(path.c_str());

    // status reports the current pattern and (now-off) file handle.
    {
        auto* args = new HeapMap();
        args->set("op", Value::from(HeapString::create("status")));
        auto* r = call(args);
        ASSERT_NE(r, nullptr);
        EXPECT_TRUE(r->has("pattern"));
        EXPECT_TRUE(r->has("file"));
        EXPECT_TRUE(r->has("mq"));
        r->release();
    }

    // collect narrows the pattern.
    {
        auto* args = new HeapMap();
        args->set("op", Value::from(HeapString::create("collect")));
        args->set("pattern",
                  Value::from(HeapString::create("etil.evolution.substitute.**")));
        auto* r = call(args);
        ASSERT_NE(r, nullptr);
        EXPECT_FALSE(r->has("error"));
        r->release();
    }

    // unknown op is reported cleanly.
    {
        auto* args = new HeapMap();
        args->set("op", Value::from(HeapString::create("bogus")));
        auto* r = call(args);
        ASSERT_NE(r, nullptr);
        EXPECT_TRUE(r->has("error"));
        r->release();
    }
}

// Cross-session: A registers log.collector; a *different* session B controls
// it (turns on the file sink), proving the collector is shared/server-wide.
TEST_F(ServiceTilTest, LogCollectorCrossSession) {
    Session A(channels_, manager_.get(), "session-A");
    Session B(channels_, manager_.get(), "session-B");
    for (Session* s : {&A, &B}) {
        s->grant_all_services();
        s->perms.channels_enabled = true;
        s->perms.channels_route_admin = true;
        etil::manifold::ChannelGrant g;
        g.pattern = "etil.evolution.**";
        g.actions = etil::manifold::ChannelAction::Route |
                    etil::manifold::ChannelAction::Read;
        g.effect = etil::manifold::ChannelGrant::Effect::Allow;
        s->perms.channel_grants.push_back(g);
    }

    const std::string path = "/tmp/etil-lc-xsession.log";
    std::remove(path.c_str());

    auto* xt = define_in_services(
        ": variable create 0 , ;\n"
        "variable _lcx-file-h\n"
        "variable _lcx-pattern\n"
        "s\" etil.evolution.**\" _lcx-pattern !\n"
        ": lcx-file-off _lcx-file-h @ dup 0= if drop else channel-route-remove 0 _lcx-file-h ! then ;\n"
        ": lcx-file-on lcx-file-off _lcx-pattern @ channel-tap-file dup 0= if drop else _lcx-file-h ! then ;\n"
        ": lcx-handler dup s\" op\" map-get s\" file-on\" s= if s\" path\" map-get lcx-file-on else drop then\n"
        "  map-new s\" ok\" true map-set s\" \" swap <reply> ;\n",
        "lcx-handler", A);
    A.push_str("log.collector.x");
    A.ctx().data_stack().push(Value::from_xt(xt));
    ASSERT_TRUE(prim_svc_register(A.ctx()));
    ASSERT_TRUE(A.ctx().data_stack().pop().has_value());

    etil::core::set_pipeline_wait_timeout_seconds(2.0);

    // B (not the registrant) turns the file sink on.
    auto* args = new HeapMap();
    args->set("op", Value::from(HeapString::create("file-on")));
    args->set("path", Value::from(HeapString::create(path)));
    B.push_str("log.collector.x");
    B.ctx().data_stack().push(Value::from(args));
    ASSERT_TRUE(prim_svc_call(B.ctx()));
    auto* r = B.pop_map();
    ASSERT_NE(r, nullptr);
    EXPECT_FALSE(r->has("error")) << "bundle_err: " << bundle_err_.str();
    r->release();

    // A publishes an evolution event; the sink B installed captures it.
    etil::manifold::Message m;
    m.channel = "etil.evolution.grow";
    m.payload = std::string("xsession-grow-event");
    m.payload_type = std::type_index(typeid(std::string));
    channels_->publish(std::move(m));
    channels_->flush_for_tests();

    std::ifstream ifs(path);
    ASSERT_TRUE(ifs.is_open());
    std::string content((std::istreambuf_iterator<char>(ifs)),
                        std::istreambuf_iterator<char>());
    EXPECT_NE(content.find("xsession-grow-event"), std::string::npos)
        << "cross-session capture failed; content:\n" << content;
    std::remove(path.c_str());
}

// --- Phase 4: route lifetime (Service ownership, unregister/detach cascade) --

// A tap installed by a service handler is owned by that SERVICE (not left as
// an immortal Process route), so it appears in the ChannelService's
// per-service cascade index keyed by the service handle.
TEST_F(ServiceTilTest, HandlerTapIsServiceOwned) {
    Session A(channels_, manager_.get(), "session-A");
    grant_collector_perms(A);
    etil::core::set_pipeline_wait_timeout_seconds(2.0);

    auto handle = register_file_collector("log.collector", "lc1", A);
    ASSERT_NE(handle, 0u);
    EXPECT_TRUE(channels_->routes_for_service(handle).empty());

    const std::string path = "/tmp/etil-lc-owned.log";
    std::remove(path.c_str());
    auto* r = call_op(A, "log.collector", "file-on", path);
    ASSERT_NE(r, nullptr);
    EXPECT_FALSE(r->has("error")) << "bundle_err: " << bundle_err_.str();
    r->release();

    // The handler's tap is Service-owned → indexed under this handle.
    EXPECT_EQ(channels_->routes_for_service(handle).size(), 1u);
    std::remove(path.c_str());
}

// <unregister> cascade-cleans a (non-detached) service's taps: the route is
// removed from the ChannelService and stops delivering.
TEST_F(ServiceTilTest, UnregisterReapsServiceTaps) {
    Session A(channels_, manager_.get(), "session-A");
    grant_collector_perms(A);
    etil::core::set_pipeline_wait_timeout_seconds(2.0);

    auto handle = register_file_collector("log.collector", "lc2", A);
    ASSERT_NE(handle, 0u);

    const std::string path = "/tmp/etil-lc-unreg.log";
    std::remove(path.c_str());
    call_op(A, "log.collector", "file-on", path)->release();
    ASSERT_EQ(channels_->routes_for_service(handle).size(), 1u);

    // Unregister by handle (owner session A).
    A.ctx().data_stack().push(Value(static_cast<int64_t>(handle)));
    ASSERT_TRUE(prim_svc_unregister(A.ctx()));

    // The tap is gone from the index...
    EXPECT_TRUE(channels_->routes_for_service(handle).empty());
    // ...and truly removed: a subsequent evolution event is NOT captured.
    publish_evolution("etil.evolution.substitute", "after-unregister");
    EXPECT_EQ(slurp(path).find("after-unregister"), std::string::npos)
        << "tap still delivered after <unregister>";
    std::remove(path.c_str());
}

// <detach> reparents the service's taps to immortal Process ownership: they
// survive BOTH the detach-index drop and a later <unregister>, and keep
// delivering — the "fleet-wide collector outlives its registrant" contract.
TEST_F(ServiceTilTest, DetachKeepsTapsPastUnregister) {
    Session A(channels_, manager_.get(), "session-A");
    grant_collector_perms(A);
    etil::core::set_pipeline_wait_timeout_seconds(2.0);

    auto handle = register_file_collector("log.collector", "lc3", A);
    ASSERT_NE(handle, 0u);

    const std::string path = "/tmp/etil-lc-detach.log";
    std::remove(path.c_str());
    call_op(A, "log.collector", "file-on", path)->release();
    ASSERT_EQ(channels_->routes_for_service(handle).size(), 1u);

    // Detach: routes orphaned out of both cascade indices...
    A.ctx().data_stack().push(Value(static_cast<int64_t>(handle)));
    ASSERT_TRUE(prim_svc_detach(A.ctx()));
    EXPECT_TRUE(channels_->routes_for_service(handle).empty());
    // ...but the tap still delivers (route alive, just immortal now).
    publish_evolution("etil.evolution.grow", "after-detach");
    EXPECT_NE(slurp(path).find("after-detach"), std::string::npos)
        << "detach dropped the live tap";

    // Unregister the detached service: taps must survive.
    A.ctx().data_stack().push(Value(static_cast<int64_t>(handle)));
    ASSERT_TRUE(prim_svc_unregister(A.ctx()));
    publish_evolution("etil.evolution.grow", "after-detach-unregister");
    EXPECT_NE(slurp(path).find("after-detach-unregister"), std::string::npos)
        << "detached tap was reaped by <unregister>";
    std::remove(path.c_str());
}

} // namespace
