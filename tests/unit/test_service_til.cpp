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
#include "etil/core/heap_map.hpp"
#include "etil/core/heap_object.hpp"
#include "etil/core/heap_string.hpp"
#include "etil/core/interpreter.hpp"
#include "etil/core/interpreter_bootstrap.hpp"
#include "etil/core/pipeline_wait.hpp"
#include "etil/core/value_helpers.hpp"
#include "etil/core/word_impl.hpp"
#include "etil/manifold/service.hpp"
#include "etil/mcp/role_permissions.hpp"
#include "etil/services/service_manager.hpp"
#include "etil/services/service_primitives.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <memory>
#include <sstream>
#include <string>

namespace {

using etil::core::ExecutionContext;
using etil::core::HeapMap;
using etil::core::HeapString;
using etil::core::Value;
using etil::core::WordImpl;
using etil::services::ServiceHandle;
using etil::services::ServiceManager;
using etil::services::prim_svc_call;
using etil::services::prim_svc_evaluate;
using etil::services::prim_svc_register;
using etil::services::prim_svc_reply;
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

// <call> on an unknown service times out → result map carries
// {"error": "timeout", ...}.
TEST_F(ServiceTilTest, CallWithoutHandlerReturnsTimeout) {
    Session A(channels_, manager_.get(), "session-A");
    A.grant_all_services();

    auto* args = new HeapMap();
    A.push_str("svc.nonexistent");
    A.ctx().data_stack().push(Value::from(args));

    etil::core::set_pipeline_wait_timeout_seconds(0.3);  // 300ms cap
    auto t0 = std::chrono::steady_clock::now();
    ASSERT_TRUE(prim_svc_call(A.ctx()));
    auto elapsed = std::chrono::steady_clock::now() - t0;

    // Should be well under the 30s default — the deadline is what
    // bounded us, not the absence of a handler.
    EXPECT_LT(elapsed, std::chrono::seconds(2));

    auto* result = A.pop_map();
    ASSERT_NE(result, nullptr);
    Value err;
    ASSERT_TRUE(result->get("error", err));
    ASSERT_EQ(err.type, Value::Type::String);
    EXPECT_EQ(std::string(err.as_string()->view()), "timeout");
    etil::core::value_release(err);
    result->release();
    etil::core::set_pipeline_wait_timeout_seconds(30.0);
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

} // namespace
