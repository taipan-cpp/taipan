// SPDX-License-Identifier: MIT
// examples/scalable_app/include/scalable_app/domain.hpp — the ONE sterile
// business module shared by all three delivery scales (ROADMAP.md Branch B,
// ARCHITECTURE.md §2 "Local → Enterprise → Cloud").
//
// Sterility: this header contains ZERO OS/networking headers — no <sys/*>,
// no <netinet/*>, no <unistd.h>. It depends only on the sterile core
// (taipan::codec annotations + to_json, taipan::core Router/ports) and the
// C++ standard library. Route registration is a plain free function
// `register_app_routes(taipan::core::Router&)`; every adapter (Local HTTP/1.1
// node, Enterprise on-prem listener, Cloud thread-per-core workers) includes
// this single header and registers these exact routes — the domain never
// changes when the deployment scale changes.
//
// Fail-Fast: P3394 annotations on the DTOs are enforced by taipan::core's
// router BEFORE the handler body runs (parse_into fires ValidationFailed ->
// HTTP 422 with the body never reaching business logic). That is the
// "Fail-Fast validation" the route registration documents.

#ifndef SCALABLE_APP_DOMAIN_HPP
#define SCALABLE_APP_DOMAIN_HPP

#include "taipan/codec/annotations.hpp"
#include "taipan/codec/to_json.hpp"
#include "taipan/web/ports.hpp"
#include "taipan/web/router.hpp"

#include <atomic>
#include <cstdint>
#include <string>
#include <utility>

namespace scalable_app::domain {

// --- DTOs ----------------------------------------------------------------------

// POST /orders body. The router validates every annotation Fail-Fast:
//   item     : 1..64 chars  (min_length / max_length -> 422 on violation)
//   quantity : 1..1000      (min_val / max_val       -> 422 on violation)
struct OrderRequest {
    [[=taipan::openapi::min_length{1}]] [[=taipan::openapi::max_length{64}]] std::string item;
    [[=taipan::openapi::min_val{1}]] [[=taipan::openapi::max_val{1000}]] int quantity{};
};

// POST /orders success body (serialised through taipan::codec::to_json).
struct OrderResponse {
    int order_id{};
    std::string item;
    int quantity{};
};

// GET /health liveness body — every scale answers the same probe.
struct HealthResponse {
    std::string status;
};

// --- business logic (pure, no I/O, no sockets) ----------------------------------
// Process-wide monotonic order id (demo stand-in for a persistence adapter);
// `std::atomic` keeps the Cloud thread-per-core workers race-free without any
// locking on the request path. Still part of the sterile domain: <atomic> is
// standard C++, not an OS header.

[[nodiscard]] inline auto place_order(const OrderRequest& req) -> OrderResponse
{
    static std::atomic<int> next_id{0};
    return OrderResponse{next_id.fetch_add(1, std::memory_order_relaxed) + 1, req.item, req.quantity};
}

// --- route registration (the single surface every adapter mounts) ---------------

inline void register_app_routes(taipan::core::Router& router)
{
    using taipan::core::HandlerResult;

    // POST /orders — Fail-Fast validation happens inside the router before this
    // handler ever runs (annotation rung of parse_into -> 422). On success the
    // response is 201 Created (explicitly passed; the router default is 201).
    router.post<OrderRequest, OrderResponse>(
        "/orders",
        [](const taipan::core::RequestHead& /*head*/, const OrderRequest& req) -> HandlerResult<OrderResponse> {
            return place_order(req);
        },
        201);

    // GET /health — liveness probe identical across Local / Enterprise / Cloud.
    router.get<HealthResponse>(
        "/health",
        [](const taipan::core::RequestHead& /*head*/) -> HandlerResult<HealthResponse> {
            return HealthResponse{"ok"};
        },
        200);
}

} // namespace scalable_app::domain

#endif // SCALABLE_APP_DOMAIN_HPP
