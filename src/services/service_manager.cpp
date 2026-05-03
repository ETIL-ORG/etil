// Copyright (c) 2026 Mark Deazley. All rights reserved.
// SPDX-License-Identifier: BSD-3-Clause

#include "etil/services/service_manager.hpp"

#include "etil/core/dictionary.hpp"
#include "etil/core/interpreter.hpp"
#include "etil/core/interpreter_bootstrap.hpp"

#include <ostream>
#include <streambuf>

namespace etil::services {

namespace {

// Discard streambuf — the services-bundle's stdout/stderr default to
// /dev/null. Callers of <evaluate> see compilation diagnostics through
// their own ctx.err() (Phase 3 forwards via interp.evaluate_string's
// diagnostics, which currently land in the bundle's err stream — Phase 4
// will reroute per-handler output to the caller's session buffer).
class NullBuf : public std::streambuf {
protected:
    int_type overflow(int_type ch) override { return ch; }
};

std::unique_ptr<std::ostream> make_null_stream() {
    static NullBuf null_buf;  // shared, stateless
    return std::make_unique<std::ostream>(&null_buf);
}

} // namespace

ServiceManager::ServiceManager(etil::manifold::ChannelService* channels)
    : channels_(channels)
    , out_sink_(make_null_stream())
    , err_sink_(make_null_stream()) {
    // Bootstrap the services-bundle. BootstrapMode::Mcp matches the
    // server-side initialization (same primitives, evolution + selection
    // engines wired). Empty startup_files: builtins.til and help.til are
    // already loaded in each session's bundle; the services-bundle is
    // just for cross-session handler definitions (Phase 4+ will populate
    // it via <register>).
    bundle_ = etil::core::bootstrap_interpreter(
        etil::core::BootstrapMode::Mcp,
        *out_sink_,
        *err_sink_,
        /*startup_files=*/{});
}

ServiceManager::~ServiceManager() = default;

etil::core::Dictionary& ServiceManager::dict() {
    return *bundle_->dict;
}

etil::core::Interpreter& ServiceManager::interp() {
    return *bundle_->interp;
}

} // namespace etil::services
