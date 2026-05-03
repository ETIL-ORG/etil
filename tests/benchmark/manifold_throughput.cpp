// Copyright (c) 2026 Mark Deazley. All rights reserved.
// SPDX-License-Identifier: BSD-3-Clause
//
// Phase 7 (v2.16.8) of 20260502G — Manifold publish throughput
// benchmarks. Targets per 502F §16:
//
//   BM_ChannelPublish_NoSubs                > 5M msg/s
//   BM_ChannelPublish_SingleSub_NoTransforms > 1M msg/s
//   BM_ChannelPublish_SingleSub_RBAC         > 500K msg/s
//   BM_ChannelPublish_SingleSub_AsyncDispatch > 200K msg/s
//
// The async-dispatch case requires the Phase 5a.3 ThreadDispatcher;
// it is gated on ETIL_MANIFOLD_ASYNC_DISPATCH_ENABLED at compile
// time and skipped otherwise.

#include "etil/manifold/message.hpp"
#include "etil/manifold/route_spec.hpp"
#include "etil/manifold/service.hpp"
#include "etil/manifold/sink.hpp"
#include "etil/mcp/role_permissions.hpp"

#include <benchmark/benchmark.h>

#include <atomic>
#include <memory>
#include <string>
#include <typeindex>

using etil::manifold::ChannelService;
using etil::manifold::DeliveryMode;
using etil::manifold::ISink;
using etil::manifold::Message;
using etil::manifold::RouteSpec;
using etil::manifold::make_default_channel_service;

namespace {

class CountingSink : public ISink {
public:
    void accept(const Message& /*msg*/) override {
        count_.fetch_add(1, std::memory_order_relaxed);
    }
    uint64_t count() const { return count_.load(std::memory_order_relaxed); }
private:
    std::atomic<uint64_t> count_{0};
};

Message make_msg(const std::string& channel) {
    Message m;
    m.channel = channel;
    m.payload = std::string("x");
    m.payload_type = std::type_index(typeid(std::string));
    return m;
}

} // namespace

// --- BM_ChannelPublish_NoSubs ------------------------------------------
//
// No routes attached. publish() walks zero matching routes; the cost
// is dominated by origin-stamping and the sequence-number bump.

static void BM_ChannelPublish_NoSubs(benchmark::State& state) {
    auto svc = make_default_channel_service();
    const std::string channel = "etil.bench.no-subs";

    for (auto _ : state) {
        svc->publish(make_msg(channel), nullptr);
    }
    state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_ChannelPublish_NoSubs)->UseRealTime();

// --- BM_ChannelPublish_SingleSub_NoTransforms --------------------------
//
// One Inline-delivery route with a counting sink. Inline avoids the
// ring-buffer queue overhead, isolating the per-publish cost.

static void BM_ChannelPublish_SingleSub_NoTransforms(benchmark::State& state) {
    auto svc = make_default_channel_service();
    auto sink = std::make_shared<CountingSink>();
    const std::string channel = "etil.bench.single-sub";

    RouteSpec spec;
    spec.channel_pattern = channel;
    spec.sink = sink;
    spec.delivery_mode = DeliveryMode::Inline;
    auto handle = svc->add_route(std::move(spec), nullptr);
    if (!handle.valid()) {
        state.SkipWithError("add_route failed");
        return;
    }

    for (auto _ : state) {
        svc->publish(make_msg(channel), nullptr);
    }
    svc->remove_route(handle, nullptr);
    state.SetItemsProcessed(state.iterations());
    if (sink->count() == 0) {
        state.SkipWithError("sink received zero messages");
    }
}
BENCHMARK(BM_ChannelPublish_SingleSub_NoTransforms)->UseRealTime();

// --- BM_ChannelPublish_SingleSub_RBAC ----------------------------------
//
// Same as above but publish with a non-null principal so the RBAC
// procedure runs. The principal carries a wildcard channel grant
// so the publish is allowed.

static void BM_ChannelPublish_SingleSub_RBAC(benchmark::State& state) {
    auto svc = make_default_channel_service();
    auto sink = std::make_shared<CountingSink>();
    const std::string channel = "etil.bench.rbac";

    RouteSpec spec;
    spec.channel_pattern = channel;
    spec.sink = sink;
    spec.delivery_mode = DeliveryMode::Inline;
    auto handle = svc->add_route(std::move(spec), nullptr);
    if (!handle.valid()) {
        state.SkipWithError("add_route failed");
        return;
    }

    etil::mcp::RolePermissions perms;
    perms.channels_enabled = true;
    etil::manifold::ChannelGrant grant;
    grant.pattern = "etil.bench.**";
    grant.actions = static_cast<uint8_t>(etil::manifold::ChannelAction::Write);
    grant.effect = etil::manifold::ChannelGrant::Effect::Allow;
    perms.channel_grants.push_back(grant);

    for (auto _ : state) {
        svc->publish(make_msg(channel), &perms);
    }
    svc->remove_route(handle, nullptr);
    state.SetItemsProcessed(state.iterations());
    if (sink->count() == 0) {
        state.SkipWithError("sink received zero messages");
    }
}
BENCHMARK(BM_ChannelPublish_SingleSub_RBAC)->UseRealTime();

// --- BM_ChannelPublish_SingleSub_AsyncDispatch -------------------------
//
// Requires the Phase 5a.3 ThreadDispatcher, which is gated on the
// ETIL_MANIFOLD_ASYNC_DISPATCH_ENABLED CMake option. When the option
// is OFF (the default in 2026-05) we register a benchmark that
// reports SkipWithError so the report still surfaces it as a known
// gap rather than silently dropping it.

#ifdef ETIL_MANIFOLD_ASYNC_DISPATCH_ENABLED
static void BM_ChannelPublish_SingleSub_AsyncDispatch(benchmark::State& state) {
    auto svc = make_default_channel_service();
    auto sink = std::make_shared<CountingSink>();
    const std::string channel = "etil.bench.async";

    RouteSpec spec;
    spec.channel_pattern = channel;
    spec.sink = sink;
    spec.delivery_mode = DeliveryMode::RingBuffered;
    spec.buffer_capacity = 4096;
    auto handle = svc->add_route(std::move(spec), nullptr);
    if (!handle.valid()) {
        state.SkipWithError("add_route failed");
        return;
    }
    for (auto _ : state) {
        svc->publish(make_msg(channel), nullptr);
    }
    svc->flush_for_tests();
    svc->remove_route(handle, nullptr);
    state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_ChannelPublish_SingleSub_AsyncDispatch)->UseRealTime();
#else
static void BM_ChannelPublish_SingleSub_AsyncDispatch(benchmark::State& state) {
    for (auto _ : state) {
        // No-op iteration so gbench can compute a baseline.
    }
    state.SkipWithError("ETIL_MANIFOLD_ASYNC_DISPATCH_ENABLED is OFF — Phase 5a.3");
}
BENCHMARK(BM_ChannelPublish_SingleSub_AsyncDispatch)->UseRealTime();
#endif

BENCHMARK_MAIN();
