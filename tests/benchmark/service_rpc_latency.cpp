// Copyright (c) 2026 Mark Deazley. All rights reserved.
// SPDX-License-Identifier: BSD-3-Clause
//
// Phase 7 (v2.16.8) of 20260502G — service-call latency / throughput
// benchmarks. Targets per 502F §16:
//
//   BM_ServiceCallSync_Empty      mean < 10µs   (P50 in spec; mean is the
//                                                proxy reported by gbench
//                                                without a distribution-
//                                                tracking custom statistic)
//   BM_ServiceCallSync_SmallMap   mean < 10µs
//   BM_ServiceCallAsync_Throughput  > 100k calls/sec
//   BM_ServiceRegisterUnregister  mean < 1ms
//
// The fixtures here construct a ChannelService + ServiceManager once
// and reuse them across iterations. Each <call> goes through the
// production prim_svc_call path: JSON-serialize args, install a
// per-call reply route, publish, drain reply on a CV, parse JSON
// back. The handler is a minimal C++ primitive registered directly
// into the services-bundle so the per-call cost we measure is
// dominated by the manager + Manifold round-trip rather than by
// TIL interpretation overhead.

#include "etil/core/dictionary.hpp"
#include "etil/core/execution_context.hpp"
#include "etil/core/heap_map.hpp"
#include "etil/core/heap_object.hpp"
#include "etil/core/heap_string.hpp"
#include "etil/core/interpreter.hpp"
#include "etil/core/interpreter_bootstrap.hpp"
#include "etil/core/pipeline_wait.hpp"
#include "etil/core/primitives.hpp"
#include "etil/core/value_helpers.hpp"
#include "etil/core/word_impl.hpp"
#include "etil/manifold/message.hpp"
#include "etil/manifold/service.hpp"
#include "etil/mcp/role_permissions.hpp"
#include "etil/services/service_manager.hpp"
#include "etil/services/service_primitives.hpp"

#include <benchmark/benchmark.h>

#include <chrono>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <typeindex>

using etil::core::ExecutionContext;
using etil::core::HeapMap;
using etil::core::HeapString;
using etil::core::Value;
using etil::core::WordImpl;
using etil::core::WordImplPtr;
using etil::services::ServiceHandle;
using etil::services::ServiceManager;

// --- Bench-side handler primitives ---------------------------------------
//
// These run on the manager's drain thread. They publish their reply
// directly onto the request's reply_channel via the bundle's ctx
// (wired in ServiceManager's constructor).

static bool bench_handler_empty(ExecutionContext& ctx) {
    // Drop the args map invoke_handler pushed.
    auto v = ctx.data_stack().pop();
    if (v) etil::core::value_release(*v);

    const auto* req = ServiceManager::current_request();
    auto* svc = ctx.channels();
    if (!req || !svc || req->reply_channel.empty()) return false;

    etil::manifold::Message m;
    m.channel = req->reply_channel;
    m.payload = std::string("{}");
    m.payload_type = std::type_index(typeid(std::string));
    svc->publish(std::move(m), nullptr);
    return true;
}

static bool bench_handler_small_map(ExecutionContext& ctx) {
    auto v = ctx.data_stack().pop();
    if (v) etil::core::value_release(*v);

    const auto* req = ServiceManager::current_request();
    auto* svc = ctx.channels();
    if (!req || !svc || req->reply_channel.empty()) return false;

    // 4-key reply, JSON-encoded inline (cheaper than going through
    // heap_map_to_json for a fixed shape).
    etil::manifold::Message m;
    m.channel = req->reply_channel;
    m.payload = std::string(R"({"a":1,"b":2,"c":3,"d":4})");
    m.payload_type = std::type_index(typeid(std::string));
    svc->publish(std::move(m), nullptr);
    return true;
}

// --- Fixtures ------------------------------------------------------------

class ServiceBenchFixture {
public:
    ServiceBenchFixture(WordImpl::FunctionPtr handler_fn) {
        channels_ = etil::manifold::make_default_channel_service();
        manager_  = std::make_unique<ServiceManager>(channels_.get());

        // Register the handler directly into the services-bundle dict
        // so register_handler can find it. We hold a one-ref on the
        // handler_xt; register_handler add_refs it for the entry, and
        // ~ServiceManager releases that ref.
        auto wp = etil::core::make_primitive("bench-handler", handler_fn,
                                             /*inputs=*/{}, /*outputs=*/{});
        handler_xt_ = wp.get();
        handler_xt_->add_ref();  // balance WordImplPtr's destructor

        // Permissive perms snapshot — services_enabled must be true
        // so the handler's <reply>-equivalent (publish on reply_channel)
        // is permitted by the bundle ctx during invoke. Default-
        // constructed RolePermissions is restrictive; a non-null perms
        // pointer with services_enabled=true is what we want.
        owner_perms_.services_enabled = true;
        handle_ = manager_->register_handler("svc.bench", handler_xt_,
                                             "owner-bench", &owner_perms_);

        // Caller-side bundle. Same wiring as a Session: channels,
        // services, session_id, and permissive perms with a wildcard
        // services_call_grants entry.
        caller_bundle_ = etil::core::bootstrap_interpreter(
            etil::core::BootstrapMode::Mcp, caller_out_, caller_err_,
            /*startup_files=*/{});
        auto& cctx = caller_bundle_->interp->context();
        cctx.set_channels(channels_.get());
        cctx.set_services(manager_.get());
        cctx.set_session_id("session-bench");

        caller_perms_.services_enabled = true;
        etil::mcp::ServiceGrant grant;
        grant.pattern = "**";
        grant.effect = etil::mcp::ServiceGrant::Effect::Allow;
        caller_perms_.services_call_grants.push_back(grant);
        cctx.set_permissions(&caller_perms_);

        // Generous deadline — the benchmark itself should terminate
        // long before this fires; the deadline only catches a hung
        // round-trip.
        etil::core::set_pipeline_wait_timeout_seconds(10.0);
    }

    ~ServiceBenchFixture() {
        if (handle_ != 0) manager_->unregister_handler(handle_);
        manager_.reset();
        channels_.reset();
        if (handler_xt_) handler_xt_->release();
        etil::core::set_pipeline_wait_timeout_seconds(30.0);
    }

    ExecutionContext& caller_ctx() {
        return caller_bundle_->interp->context();
    }

private:
    std::shared_ptr<etil::manifold::ChannelService> channels_;
    std::unique_ptr<ServiceManager> manager_;
    WordImpl* handler_xt_ = nullptr;
    ServiceHandle handle_ = 0;
    etil::mcp::RolePermissions owner_perms_;
    etil::mcp::RolePermissions caller_perms_;
    std::ostringstream caller_out_, caller_err_;
    std::unique_ptr<etil::core::InterpreterBundle> caller_bundle_;
};

// --- BM_ServiceCallSync_Empty -------------------------------------------

static void BM_ServiceCallSync_Empty(benchmark::State& state) {
    ServiceBenchFixture fix(bench_handler_empty);
    auto& ctx = fix.caller_ctx();

    for (auto _ : state) {
        // Push name + empty map.
        ctx.data_stack().push(Value::from(HeapString::create("svc.bench")));
        ctx.data_stack().push(Value::from(new HeapMap()));

        bool ok = etil::services::prim_svc_call(ctx);
        if (!ok) {
            state.SkipWithError("prim_svc_call returned false");
            break;
        }
        // Pop and release the result map.
        auto r = ctx.data_stack().pop();
        if (r) etil::core::value_release(*r);
    }
    state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_ServiceCallSync_Empty)->UseRealTime();

// --- BM_ServiceCallSync_SmallMap ----------------------------------------

static void BM_ServiceCallSync_SmallMap(benchmark::State& state) {
    ServiceBenchFixture fix(bench_handler_small_map);
    auto& ctx = fix.caller_ctx();

    for (auto _ : state) {
        // Build a 4-key args map per iteration. The setup cost is
        // included in the measurement (matches realistic call sites
        // that build an args map per call).
        auto* args = new HeapMap();
        args->set("a", Value(int64_t(1)));
        args->set("b", Value(int64_t(2)));
        args->set("c", Value(int64_t(3)));
        args->set("d", Value(int64_t(4)));

        ctx.data_stack().push(Value::from(HeapString::create("svc.bench")));
        ctx.data_stack().push(Value::from(args));

        bool ok = etil::services::prim_svc_call(ctx);
        if (!ok) {
            state.SkipWithError("prim_svc_call returned false");
            break;
        }
        auto r = ctx.data_stack().pop();
        if (r) etil::core::value_release(*r);
    }
    state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_ServiceCallSync_SmallMap)->UseRealTime();

// --- BM_ServiceCallAsync_Throughput -------------------------------------
//
// Each iteration fires N async calls then drains all N replies via
// the per-call subjects. Items processed = N * iterations, so the
// rate gbench reports is calls/sec.

static void BM_ServiceCallAsync_Throughput(benchmark::State& state) {
    ServiceBenchFixture fix(bench_handler_empty);
    auto& ctx = fix.caller_ctx();
    constexpr int kBatch = 1000;

    for (auto _ : state) {
        // Fire kBatch async calls. Each pushes (request-id, reply-obs).
        // We collect the obs handles in a vector, then drain them all.
        std::vector<Value> obs_values;
        obs_values.reserve(kBatch);
        for (int i = 0; i < kBatch; ++i) {
            ctx.data_stack().push(Value::from(HeapString::create("svc.bench")));
            ctx.data_stack().push(Value::from(new HeapMap()));
            if (!etil::services::prim_svc_call_async(ctx)) {
                state.SkipWithError("prim_svc_call_async returned false");
                break;
            }
            // TOS: reply-obs, TOS-1: request-id.
            auto obs_v = ctx.data_stack().pop();
            auto rid_v = ctx.data_stack().pop();
            if (rid_v) etil::core::value_release(*rid_v);
            if (obs_v) obs_values.push_back(*obs_v);
        }

        // Drain — release each observable, which closes its subject
        // and removes the route. The drain thread has already (or
        // soon will) deliver the replies. We don't actually wait for
        // each reply; the throughput we care about is publish-side
        // queuing rate. (A future variant could drain via
        // obs-subscribe to measure end-to-end async latency.)
        for (auto& v : obs_values) etil::core::value_release(v);
        obs_values.clear();
    }
    state.SetItemsProcessed(state.iterations() * kBatch);
}
BENCHMARK(BM_ServiceCallAsync_Throughput)->UseRealTime();

// --- BM_ServiceRegisterUnregister ---------------------------------------

static void BM_ServiceRegisterUnregister(benchmark::State& state) {
    auto channels = etil::manifold::make_default_channel_service();
    ServiceManager mgr(channels.get());

    auto wp = etil::core::make_primitive("bench-noop", bench_handler_empty,
                                         {}, {});
    auto* xt = wp.get();
    xt->add_ref();

    etil::mcp::RolePermissions perms;
    perms.services_enabled = true;

    int counter = 0;
    for (auto _ : state) {
        // Use a fresh name each iteration so duplicate-detection
        // doesn't reject. Name allocation is included in the cost.
        std::string name = "svc.cycle-" + std::to_string(counter++);
        auto h = mgr.register_handler(name, xt, "owner", &perms);
        if (h == 0) { state.SkipWithError("register_handler returned 0"); break; }
        if (!mgr.unregister_handler(h)) {
            state.SkipWithError("unregister_handler returned false");
            break;
        }
    }
    state.SetItemsProcessed(state.iterations());
    xt->release();
}
BENCHMARK(BM_ServiceRegisterUnregister)->UseRealTime();

BENCHMARK_MAIN();
