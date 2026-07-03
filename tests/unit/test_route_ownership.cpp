// Copyright (c) 2026 Mark Deazley. All rights reserved.
// SPDX-License-Identifier: BSD-3-Clause
//
// Phase 2 (v2.16.2) — verify RouteSpec::owner population in the reverse
// indices on DefaultChannelService. Per design: 20260502D §8 + F5.

#include "etil/manifold/route_spec.hpp"
#include "etil/manifold/service.hpp"
#include "etil/manifold/sinks.hpp"

#include <gtest/gtest.h>

#include <memory>
#include <string>

using namespace etil::manifold;

namespace {

RouteSpec make_spec(std::string pattern) {
    RouteSpec s;
    s.channel_pattern = std::move(pattern);
    s.sink = make_observable_sink_stub();
    return s;
}

class RouteOwnershipTest : public ::testing::Test {
protected:
    std::shared_ptr<ChannelService> svc_ = make_default_channel_service();
};

TEST_F(RouteOwnershipTest, ProcessOwnedRouteNotIndexed) {
    auto spec = make_spec("etil.test.proc");
    // Default owner is RouteOwner::Process — leave it.
    auto h = svc_->add_route(std::move(spec));
    ASSERT_TRUE(h.valid());
    EXPECT_EQ(svc_->routes_for_session("any-session").size(), 0u);
    EXPECT_EQ(svc_->routes_for_service(123).size(), 0u);
}

TEST_F(RouteOwnershipTest, SessionOwnedRouteAppearsInSessionIndex) {
    auto spec = make_spec("etil.test.sess");
    spec.owner.kind = RouteOwner::Session;
    spec.owner.session_id = "sess-A";
    auto h = svc_->add_route(std::move(spec));
    ASSERT_TRUE(h.valid());

    auto handles = svc_->routes_for_session("sess-A");
    ASSERT_EQ(handles.size(), 1u);
    EXPECT_EQ(handles[0], h);

    EXPECT_EQ(svc_->routes_for_session("sess-other").size(), 0u);
    EXPECT_EQ(svc_->routes_for_service(0).size(), 0u);
}

TEST_F(RouteOwnershipTest, ServiceOwnedRouteAppearsInBothIndices) {
    auto spec = make_spec("etil.test.svc");
    spec.owner.kind = RouteOwner::Service;
    spec.owner.session_id = "sess-B";
    spec.owner.service_handle = 42;
    auto h = svc_->add_route(std::move(spec));
    ASSERT_TRUE(h.valid());

    // Service-owned routes are indexed by both session_id (so registrant
    // session destruction cascades to non-detached service's routes) AND
    // service_handle (so service-unregister cleans up directly).
    auto by_svc = svc_->routes_for_service(42);
    ASSERT_EQ(by_svc.size(), 1u);
    EXPECT_EQ(by_svc[0], h);

    auto by_sess = svc_->routes_for_session("sess-B");
    ASSERT_EQ(by_sess.size(), 1u);
    EXPECT_EQ(by_sess[0], h);
}

TEST_F(RouteOwnershipTest, RemoveRouteCleansBothIndices) {
    auto spec = make_spec("etil.test.cleanup");
    spec.owner.kind = RouteOwner::Service;
    spec.owner.session_id = "sess-C";
    spec.owner.service_handle = 7;
    auto h = svc_->add_route(std::move(spec));
    ASSERT_TRUE(h.valid());

    EXPECT_EQ(svc_->routes_for_service(7).size(), 1u);
    EXPECT_EQ(svc_->routes_for_session("sess-C").size(), 1u);

    svc_->remove_route(h);

    EXPECT_EQ(svc_->routes_for_service(7).size(), 0u);
    EXPECT_EQ(svc_->routes_for_session("sess-C").size(), 0u);
}

TEST_F(RouteOwnershipTest, MultipleRoutesPerSessionAccumulate) {
    auto add_for = [&](const std::string& sess, const std::string& pat) {
        auto spec = make_spec(pat);
        spec.owner.kind = RouteOwner::Session;
        spec.owner.session_id = sess;
        return svc_->add_route(std::move(spec));
    };
    auto h1 = add_for("sess-D", "etil.test.d.one");
    auto h2 = add_for("sess-D", "etil.test.d.two");
    auto h3 = add_for("sess-E", "etil.test.e.one");

    EXPECT_EQ(svc_->routes_for_session("sess-D").size(), 2u);
    EXPECT_EQ(svc_->routes_for_session("sess-E").size(), 1u);

    svc_->remove_route(h1);
    EXPECT_EQ(svc_->routes_for_session("sess-D").size(), 1u);
    svc_->remove_route(h2);
    EXPECT_EQ(svc_->routes_for_session("sess-D").size(), 0u);
    svc_->remove_route(h3);
    EXPECT_EQ(svc_->routes_for_session("sess-E").size(), 0u);
}

// orphan_service_routes reparents a service's routes to Process: they leave
// BOTH cascade indices (so neither <unregister> nor session-end reaps them)
// but the routes themselves remain live. Backs the <detach> contract.
TEST_F(RouteOwnershipTest, OrphanServiceRoutesLeavesBothIndices) {
    auto add_svc = [&](const std::string& pat) {
        auto spec = make_spec(pat);
        spec.owner.kind = RouteOwner::Service;
        spec.owner.session_id = "sess-O";
        spec.owner.service_handle = 99;
        return svc_->add_route(std::move(spec));
    };
    auto h1 = add_svc("etil.test.o.one");
    auto h2 = add_svc("etil.test.o.two");
    ASSERT_TRUE(h1.valid());
    ASSERT_TRUE(h2.valid());
    ASSERT_EQ(svc_->routes_for_service(99).size(), 2u);
    ASSERT_EQ(svc_->routes_for_session("sess-O").size(), 2u);

    svc_->orphan_service_routes(99);

    // Gone from both indices...
    EXPECT_EQ(svc_->routes_for_service(99).size(), 0u);
    EXPECT_EQ(svc_->routes_for_session("sess-O").size(), 0u);
    // ...but the routes still exist: remove_route finds and drops them
    // without error, and re-orphaning is a no-op.
    svc_->orphan_service_routes(99);  // idempotent, no crash
    svc_->remove_route(h1);
    svc_->remove_route(h2);
}

TEST_F(RouteOwnershipTest, OrphanUnknownServiceHandleIsNoOp) {
    svc_->orphan_service_routes(0);        // zero handle guarded
    svc_->orphan_service_routes(123456);   // unknown handle
    SUCCEED();
}

TEST_F(RouteOwnershipTest, EmptySessionIdNotIndexed) {
    // Defensive: kind=Session but session_id empty should not index
    // (would otherwise create an "" bucket).
    auto spec = make_spec("etil.test.empty");
    spec.owner.kind = RouteOwner::Session;
    spec.owner.session_id = "";
    auto h = svc_->add_route(std::move(spec));
    ASSERT_TRUE(h.valid());
    EXPECT_EQ(svc_->routes_for_session("").size(), 0u);
}

}  // namespace
