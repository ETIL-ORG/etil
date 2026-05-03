// Copyright (c) 2026 Mark Deazley. All rights reserved.
// SPDX-License-Identifier: BSD-3-Clause
//
// Phase 4 (v2.16.5) of 20260502G — verify the ServiceManager's
// dispatch path:
//   - register_handler captures owner permissions + session_id
//   - dispatch (synchronous and via the drain thread) invokes the
//     handler under the swapped ctx, restores afterward
//   - two handlers with different owners route correctly
//   - cycle in the inbound call_chain is rejected
//   - handler exceptions are caught
//   - unregister cleans up

#include "etil/core/dictionary.hpp"
#include "etil/core/execution_context.hpp"
#include "etil/core/interpreter.hpp"
#include "etil/core/primitives.hpp"
#include "etil/core/word_impl.hpp"
#include "etil/manifold/message.hpp"
#include "etil/manifold/service.hpp"
#include "etil/mcp/role_permissions.hpp"
#include "etil/services/service_manager.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <typeindex>

namespace {

using etil::core::ExecutionContext;
using etil::core::Value;
using etil::core::WordImpl;
using etil::core::WordImplPtr;
using etil::manifold::Message;
using etil::services::ServiceEntry;
using etil::services::ServiceHandle;
using etil::services::ServiceManager;
using etil::services::ServiceRequest;

// --- Test handler infrastructure ------------------------------------------
//
// The drain thread invokes a WordImpl* via execute_xt. For C++ tests we
// build a primitive that records what it sees: ctx.permissions(),
// ctx.session_id(), and ServiceManager::current_request() (the thread-
// local set by invoke_handler).

struct CapturedInvocation {
    std::mutex mu;
    std::condition_variable cv;
    int call_count = 0;
    const etil::mcp::RolePermissions* perms_seen = nullptr;
    std::string sid_seen;
    std::string svc_name_seen;
    std::string request_id_seen;
    bool retval = true;            // what the next handler call returns
    bool throw_on_invoke = false;  // make the handler throw
};

// One global pointer per running test (each test owns a single
// CapturedInvocation). Tests reset this in SetUp.
CapturedInvocation* g_capture = nullptr;

bool capture_handler(ExecutionContext& ctx) {
    if (!g_capture) return true;
    {
        std::lock_guard<std::mutex> lock(g_capture->mu);
        g_capture->call_count++;
        g_capture->perms_seen = ctx.permissions();
        g_capture->sid_seen = ctx.session_id();
        if (auto* req = ServiceManager::current_request()) {
            g_capture->svc_name_seen = req->service_name;
            g_capture->request_id_seen = req->request_id;
        }
    }
    g_capture->cv.notify_all();
    if (g_capture->throw_on_invoke) {
        throw std::runtime_error("handler threw on purpose");
    }
    return g_capture->retval;
}

// Build a WordImpl wrapping capture_handler. Caller takes one ref
// (returned via raw pointer); Test fixture releases it on tear-down
// (the manager keeps its own add_ref taken in register_handler).
WordImpl* make_capture_xt() {
    auto p = etil::core::make_primitive("test-svc-capture", capture_handler,
                                        /*inputs=*/{}, /*outputs=*/{});
    // WordImplPtr is RAII; release it but keep the underlying pointer
    // (with one ref).  The caller now owns the ref.
    WordImpl* raw = p.get();
    raw->add_ref();  // balance the WordImplPtr destructor's release
    return raw;
}

class ServiceManagerCoreTest : public ::testing::Test {
protected:
    void SetUp() override {
        capture_ = std::make_unique<CapturedInvocation>();
        g_capture = capture_.get();
        channels_ = etil::manifold::make_default_channel_service();
        // Pass channels to enable the drain thread.
        manager_ = std::make_unique<ServiceManager>(channels_.get());
        handler_xt_ = make_capture_xt();
    }

    void TearDown() override {
        manager_.reset();   // joins drain thread, releases handler refs
        channels_.reset();
        if (handler_xt_) {
            handler_xt_->release();
            handler_xt_ = nullptr;
        }
        g_capture = nullptr;
        capture_.reset();
    }

    // Synthetic permissions for a registrant — services_enabled true
    // so the handler-side ctx looks like a session that's allowed to
    // run services.
    static etil::mcp::RolePermissions make_owner_perms() {
        etil::mcp::RolePermissions p;
        p.services_enabled = true;
        return p;
    }

    Message make_request(const std::string& service_name,
                         const std::string& request_id = "req-1",
                         const std::string& caller_sid = "caller-X") {
        Message m;
        m.channel = "etil.service." + service_name + ".req";
        m.payload = std::string{};
        m.payload_type = std::type_index(typeid(std::string));
        m.tags["service-request-id"] = request_id;
        m.tags["service-reply-channel"] =
            "etil.service." + service_name + ".reply." + request_id;
        m.tags["service-caller-session"] = caller_sid;
        return m;
    }

    bool wait_for_calls(int n, std::chrono::milliseconds timeout =
                        std::chrono::milliseconds(2000)) {
        std::unique_lock<std::mutex> lock(capture_->mu);
        return capture_->cv.wait_for(lock, timeout, [&] {
            return capture_->call_count >= n;
        });
    }

    std::unique_ptr<CapturedInvocation> capture_;
    std::shared_ptr<etil::manifold::ChannelService> channels_;
    std::unique_ptr<ServiceManager> manager_;
    WordImpl* handler_xt_ = nullptr;
};

TEST_F(ServiceManagerCoreTest, RegisterAndUnregister) {
    auto perms = make_owner_perms();
    ServiceHandle h = manager_->register_handler("svc-A", handler_xt_,
                                                 "owner-sid", &perms);
    ASSERT_NE(h, 0u);
    EXPECT_TRUE(manager_->has_service("svc-A"));

    EXPECT_TRUE(manager_->unregister_handler(h));
    EXPECT_FALSE(manager_->has_service("svc-A"));
    EXPECT_FALSE(manager_->unregister_handler(h));  // double-unregister
}

TEST_F(ServiceManagerCoreTest, DuplicateRegistrationRejected) {
    auto perms = make_owner_perms();
    ASSERT_NE(0u, manager_->register_handler("svc-dup", handler_xt_,
                                             "owner", &perms));
    EXPECT_EQ(0u, manager_->register_handler("svc-dup", handler_xt_,
                                             "owner-2", &perms));
}

// Synchronous dispatch — bypass the drain thread queue. Handler should
// see the registrant's permissions + session_id swapped in.
TEST_F(ServiceManagerCoreTest, SyncDispatchSwapsCtx) {
    auto perms = make_owner_perms();
    ASSERT_NE(0u, manager_->register_handler("svc-swap", handler_xt_,
                                             "registrant-sid", &perms));

    EXPECT_TRUE(manager_->dispatch_request_for_test(make_request("svc-swap",
                                                                 "req-A",
                                                                 "caller-Y")));

    EXPECT_EQ(capture_->call_count, 1);
    EXPECT_EQ(capture_->sid_seen, "registrant-sid");
    EXPECT_EQ(capture_->svc_name_seen, "svc-swap");
    EXPECT_EQ(capture_->request_id_seen, "req-A");
    // perms_seen must point at the manager's owner_permissions copy
    // (NOT the local 'perms' on the test stack, which is just the
    // initial-register snapshot).
    ASSERT_NE(capture_->perms_seen, nullptr);
    EXPECT_TRUE(capture_->perms_seen->services_enabled);

    // Stats reflect the call.
    ServiceManager::EntryStats st{};
    ASSERT_TRUE(manager_->stats_for("svc-swap", st));
    EXPECT_EQ(st.total_handled, 1u);
    EXPECT_EQ(st.total_failed, 0u);
}

// End-to-end via the drain thread: publish() → wildcard subscription →
// drain thread → invoke handler.
TEST_F(ServiceManagerCoreTest, DrainThreadDeliversPublishedRequest) {
    auto perms = make_owner_perms();
    ASSERT_NE(0u, manager_->register_handler("svc-async", handler_xt_,
                                             "owner-async", &perms));

    auto outcome = channels_->publish(make_request("svc-async", "req-async"));
    EXPECT_TRUE(outcome.accepted);
    EXPECT_GE(outcome.routes_matched, 1u);  // wildcard sub should match

    ASSERT_TRUE(wait_for_calls(1)) << "handler did not fire on drain thread";
    EXPECT_EQ(capture_->sid_seen, "owner-async");
    EXPECT_EQ(capture_->svc_name_seen, "svc-async");
}

// Two handlers with different owners — each request lands on the right
// one with the right ctx.
TEST_F(ServiceManagerCoreTest, TwoHandlersRouteByName) {
    auto perms_A = make_owner_perms();
    auto perms_B = make_owner_perms();
    auto* xt_A = handler_xt_;          // shared capture handler
    auto* xt_B = make_capture_xt();    // separate WordImpl, same body

    ASSERT_NE(0u, manager_->register_handler("svc-aa", xt_A, "sid-AA", &perms_A));
    ASSERT_NE(0u, manager_->register_handler("svc-bb", xt_B, "sid-BB", &perms_B));

    EXPECT_TRUE(manager_->dispatch_request_for_test(
        make_request("svc-aa", "r1", "c1")));
    EXPECT_EQ(capture_->sid_seen, "sid-AA");

    EXPECT_TRUE(manager_->dispatch_request_for_test(
        make_request("svc-bb", "r2", "c2")));
    EXPECT_EQ(capture_->sid_seen, "sid-BB");
    EXPECT_EQ(capture_->call_count, 2);

    // We added an extra add_ref for xt_B; release it now (the manager
    // keeps its own ref taken at register_handler).
    xt_B->release();
}

// Dispatch to a name that isn't registered: returns false, no handler
// fires, no throw.
TEST_F(ServiceManagerCoreTest, UnknownServiceFailsCleanly) {
    EXPECT_FALSE(manager_->dispatch_request_for_test(
        make_request("svc-nonexistent")));
    EXPECT_EQ(capture_->call_count, 0);
}

// Malformed channel (doesn't match etil.service.<name>.req): rejected
// in decode_request → empty service_name → audit malformed → false.
TEST_F(ServiceManagerCoreTest, MalformedChannelRejected) {
    Message m;
    m.channel = "etil.something.else";
    m.payload = std::string{};
    m.payload_type = std::type_index(typeid(std::string));
    EXPECT_FALSE(manager_->dispatch_request_for_test(std::move(m)));
    EXPECT_EQ(capture_->call_count, 0);
}

// Cycle in the inbound call_chain is rejected before invoke.
TEST_F(ServiceManagerCoreTest, CycleInCallChainRejected) {
    auto perms = make_owner_perms();
    ASSERT_NE(0u, manager_->register_handler("svc-cyc", handler_xt_,
                                             "owner", &perms));

    Message m = make_request("svc-cyc");
    // Pretend we were called by ourselves earlier in the chain.
    m.tags["service-call-chain"] = "svc-cyc@earlier-caller;other@another";

    EXPECT_FALSE(manager_->dispatch_request_for_test(std::move(m)));
    EXPECT_EQ(capture_->call_count, 0);

    ServiceManager::EntryStats st{};
    ASSERT_TRUE(manager_->stats_for("svc-cyc", st));
    EXPECT_EQ(st.total_handled, 0u);
    EXPECT_EQ(st.total_failed, 0u);   // cycle counts as neither — pre-dispatch
}

// Handler returns false: dispatch reports failure and increments
// total_failed.
TEST_F(ServiceManagerCoreTest, HandlerReturningFalseCountsAsFailed) {
    auto perms = make_owner_perms();
    ASSERT_NE(0u, manager_->register_handler("svc-fail", handler_xt_,
                                             "owner", &perms));
    capture_->retval = false;

    EXPECT_FALSE(manager_->dispatch_request_for_test(make_request("svc-fail")));
    EXPECT_EQ(capture_->call_count, 1);

    ServiceManager::EntryStats st{};
    ASSERT_TRUE(manager_->stats_for("svc-fail", st));
    EXPECT_EQ(st.total_handled, 0u);
    EXPECT_EQ(st.total_failed, 1u);
}

// Handler throws: dispatch catches, reports failure, increments
// total_failed, ctx state restored.
TEST_F(ServiceManagerCoreTest, HandlerExceptionCaught) {
    auto perms = make_owner_perms();
    ASSERT_NE(0u, manager_->register_handler("svc-throw", handler_xt_,
                                             "owner-throw", &perms));
    capture_->throw_on_invoke = true;

    EXPECT_FALSE(manager_->dispatch_request_for_test(make_request("svc-throw")));
    EXPECT_EQ(capture_->call_count, 1);

    ServiceManager::EntryStats st{};
    ASSERT_TRUE(manager_->stats_for("svc-throw", st));
    EXPECT_EQ(st.total_failed, 1u);

    // After the throw the bundle's ctx must be back to its pre-invoke
    // state (no permissions, empty session_id).
    EXPECT_EQ(manager_->interp().context().permissions(), nullptr);
    EXPECT_EQ(manager_->interp().context().session_id(), "");
}

// Manager destruction joins the drain thread cleanly even when a
// handler is registered (no leaks via subject's auto-route-removal).
TEST_F(ServiceManagerCoreTest, DestructorJoinsDrainThread) {
    auto perms = make_owner_perms();
    ASSERT_NE(0u, manager_->register_handler("svc-dtor", handler_xt_,
                                             "owner", &perms));
    // Reset triggers ~ServiceManager → stop_flag + close subject + join.
    manager_.reset();
    SUCCEED();  // got here without hanging or crashing
}

// Standalone (no channels): manager constructs, no thread spawned,
// dispatch_request_for_test still works (audit publishes are no-ops).
TEST(ServiceManagerStandalone, NoChannelsPath) {
    auto cap = std::make_unique<CapturedInvocation>();
    g_capture = cap.get();

    ServiceManager mgr(/*channels=*/nullptr);
    auto* xt = make_capture_xt();
    etil::mcp::RolePermissions perms;
    perms.services_enabled = true;
    ASSERT_NE(0u, mgr.register_handler("svc-standalone", xt, "owner", &perms));

    Message m;
    m.channel = "etil.service.svc-standalone.req";
    m.payload = std::string{};
    m.payload_type = std::type_index(typeid(std::string));
    m.tags["service-request-id"] = "r";
    m.tags["service-caller-session"] = "c";
    EXPECT_TRUE(mgr.dispatch_request_for_test(std::move(m)));
    EXPECT_EQ(cap->call_count, 1);

    xt->release();
    g_capture = nullptr;
}

} // namespace
