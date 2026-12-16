// SPDX-License-Identifier: MIT
// examples/quickstart — compact taipan quickstart (Local scale, taipan::http1).
//
// One typed POST /echo route: the router pulls the request body through the
// streaming codec (parse_into<EchoRequest>), Fail-Fast validation of the P3394
// annotations replies 422 before the handler ever runs, and GET /openapi.json
// is generated from the registered routes automatically. Run with --port.

#include "taipan/http1/server.hpp"
#include "taipan/web/router.hpp"
#include "taipan/codec/annotations.hpp"

#include <cstdint>
#include <iostream>
#include <string>

struct EchoRequest {
    [[=taipan::openapi::min_length{1}]] [[=taipan::openapi::max_length{128}]] std::string message;
};
struct EchoResponse { std::string message; };

int main(int argc, char* argv[])
{
    std::uint16_t port = 8080;
    for (int i = 1; i < argc; ++i)
        if (std::string{argv[i]} == "--port" && i + 1 < argc)
            port = static_cast<std::uint16_t>(std::stoi(argv[++i]));

    taipan::core::Router router;
    router.post<EchoRequest, EchoResponse>(
        "/echo",
        [](const taipan::core::RequestHead&, const EchoRequest& req) -> taipan::core::HandlerResult<EchoResponse> {
            return EchoResponse{std::string{"echo: "} + req.message};
        },
        200);

    taipan::http1::Http1Server server{router};
    server.start(port);
    std::cout << "quickstart: listening on 127.0.0.1:" << server.bound_port() << " (POST /echo, GET /openapi.json)\n";
    server.join();
    return 0;
}
