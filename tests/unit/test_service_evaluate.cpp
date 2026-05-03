// Copyright (c) 2026 Mark Deazley. All rights reserved.
// SPDX-License-Identifier: BSD-3-Clause
//
// Phase 3 (v2.16.4) of 20260502G — verify <evaluate> compiles into the
// services-bundle's Dictionary (not the caller's), and <'> looks up
// xts there. No drain thread, no <register> yet.

#include "etil/core/dictionary.hpp"
#include "etil/core/execution_context.hpp"
#include "etil/core/heap_object.hpp"
#include "etil/core/heap_string.hpp"
#include "etil/core/interpreter.hpp"
#include "etil/core/interpreter_bootstrap.hpp"
#include "etil/core/word_impl.hpp"
#include "etil/mcp/role_permissions.hpp"
#include "etil/services/service_manager.hpp"
#include "etil/services/service_primitives.hpp"

#include <gtest/gtest.h>

#include <sstream>

namespace {

using etil::core::ExecutionContext;
using etil::core::HeapString;
using etil::core::Value;
using etil::services::prim_svc_evaluate;
using etil::services::prim_svc_tick;
using etil::services::ServiceManager;

// Fixture: caller-side bundle (Mcp mode) + a separate ServiceManager
// holding the services-bundle. Standalone mode (perms == nullptr) so
// the services_enabled gate is bypassed.
class ServiceEvaluateTest : public ::testing::Test {
protected:
    void SetUp() override {
        caller_bundle_ = etil::core::bootstrap_interpreter(
            etil::core::BootstrapMode::Mcp,
            caller_out_, caller_err_, /*startup_files=*/{});
        manager_ = std::make_unique<ServiceManager>(/*channels=*/nullptr);
        caller_bundle_->interp->context().set_services(manager_.get());
    }

    ExecutionContext& ctx() { return caller_bundle_->interp->context(); }
    etil::core::Dictionary& caller_dict() { return *caller_bundle_->dict; }
    etil::core::Dictionary& services_dict() { return manager_->dict(); }

    void push_string(std::string_view sv) {
        ctx().data_stack().push(Value::from(HeapString::create(sv)));
    }

    std::ostringstream caller_out_;
    std::ostringstream caller_err_;
    std::unique_ptr<etil::core::InterpreterBundle> caller_bundle_;
    std::unique_ptr<ServiceManager> manager_;
};

// <evaluate> compiles into the services-bundle dict, NOT the caller's.
TEST_F(ServiceEvaluateTest, EvaluateLandsInServicesDict) {
    const size_t caller_baseline = caller_dict().concept_count();
    const size_t services_baseline = services_dict().concept_count();

    push_string(": svc-double dup + ;");
    ASSERT_TRUE(prim_svc_evaluate(ctx()));

    EXPECT_TRUE(services_dict().lookup("svc-double").has_value())
        << "definition should land in services-bundle dict";
    EXPECT_FALSE(caller_dict().lookup("svc-double").has_value())
        << "definition should NOT leak into caller's dict";

    EXPECT_EQ(caller_dict().concept_count(), caller_baseline);
    EXPECT_EQ(services_dict().concept_count(), services_baseline + 1);
}

// <'> finds a previously-defined word in the services-bundle.
// Success path: (xt, true) on the stack — true on TOS.
TEST_F(ServiceEvaluateTest, TickFindsPreviouslyDefinedWord) {
    push_string(": svc-square dup * ;");
    ASSERT_TRUE(prim_svc_evaluate(ctx()));

    push_string("svc-square");
    ASSERT_TRUE(prim_svc_tick(ctx()));

    auto flag = ctx().data_stack().pop();
    ASSERT_TRUE(flag.has_value());
    EXPECT_EQ(flag->type, Value::Type::Boolean);
    EXPECT_TRUE(flag->as_bool());

    auto xt = ctx().data_stack().pop();
    ASSERT_TRUE(xt.has_value());
    EXPECT_EQ(xt->type, Value::Type::Xt);
    EXPECT_NE(xt->as_ptr, nullptr);

    // Release the addref from <'>.
    xt->release();
}

// <'> on an undefined word pushes false (no xt). Conventional
// Boolean-flag-at-TOS conditional return.
TEST_F(ServiceEvaluateTest, TickPushesFalseOnMiss) {
    const size_t baseline_depth = ctx().data_stack().size();
    push_string("nonexistent-service-word");
    ASSERT_TRUE(prim_svc_tick(ctx()));

    auto flag = ctx().data_stack().pop();
    ASSERT_TRUE(flag.has_value());
    EXPECT_EQ(flag->type, Value::Type::Boolean);
    EXPECT_FALSE(flag->as_bool());
    // No xt left under the flag — depth is back to baseline.
    EXPECT_EQ(ctx().data_stack().size(), baseline_depth);
}

// <'> can locate a built-in primitive that lives in every bundle's
// dict (e.g., +). Confirms we're consulting the services-bundle dict.
TEST_F(ServiceEvaluateTest, TickFindsBuiltinPrimitive) {
    push_string("+");
    ASSERT_TRUE(prim_svc_tick(ctx()));

    auto flag = ctx().data_stack().pop();
    ASSERT_TRUE(flag.has_value());
    EXPECT_EQ(flag->type, Value::Type::Boolean);
    EXPECT_TRUE(flag->as_bool());

    auto xt = ctx().data_stack().pop();
    ASSERT_TRUE(xt.has_value());
    EXPECT_EQ(xt->type, Value::Type::Xt);
    xt->release();
}

// Without a ServiceManager attached, <evaluate> errors cleanly without
// touching the data stack beyond consuming the source string.
TEST(ServiceEvaluateNoManager, EvaluateFailsWithoutManager) {
    std::ostringstream out, err;
    auto bundle = etil::core::bootstrap_interpreter(
        etil::core::BootstrapMode::Mcp, out, err, /*startup_files=*/{});
    auto& ctx = bundle->interp->context();
    // No set_services() — manager pointer stays null.

    ctx.data_stack().push(Value::from(HeapString::create(": foo 1 ;")));
    EXPECT_FALSE(prim_svc_evaluate(ctx));
    EXPECT_NE(err.str().find("no service manager"), std::string::npos);
}

// services_enabled=false denies <evaluate> with an actionable message.
TEST(ServiceEvaluateRBAC, EvaluateDeniedWhenServicesDisabled) {
    std::ostringstream out, err;
    auto bundle = etil::core::bootstrap_interpreter(
        etil::core::BootstrapMode::Mcp, out, err, /*startup_files=*/{});
    auto& ctx = bundle->interp->context();
    ServiceManager mgr(/*channels=*/nullptr);
    ctx.set_services(&mgr);

    etil::mcp::RolePermissions perms;
    perms.services_enabled = false;
    ctx.set_permissions(&perms);

    ctx.data_stack().push(Value::from(HeapString::create(": foo 1 ;")));
    EXPECT_FALSE(prim_svc_evaluate(ctx));
    EXPECT_NE(err.str().find("services_enabled"), std::string::npos);
}

} // namespace
