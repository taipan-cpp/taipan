// SPDX-License-Identifier: MIT
// examples/realworld/src/main_http2.cpp — Wave 4 executable HTTP/2 (h2c) server
// for the RealWorld profile (Conduit) spec.
//
// Wires InMemoryUserRepository / InMemoryArticleRepository (Wave-2 persistence
// adapter) + realworld::api::register_realworld_routes (router binding, Wave 2)
// to cpp26_stream::http2_nghttp2::Http2Server (Wave-4 transport adapter). Port
// via `--port` (default 8080); the adapter owns SIGINT/SIGTERM shutdown.

#include "cpp26_stream/http2_nghttp2/server.hpp"
#include "cpp26_stream/web/ports.hpp"
#include "cpp26_stream/web/router.hpp"

#include "realworld/api/routes.hpp"
#include "realworld/core/in_memory.hpp"

#include <cstdint>
#include <iostream>
#include <memory>
#include <string>

int main(int argc, char* argv[])
{
    int port = 8080;
    for (int i = 1; i < argc; ++i) {
        std::string arg{argv[i]};
        if (arg == "--port" && i + 1 < argc) {
            port = std::stoi(argv[++i]);
        } else if (arg.starts_with("--port=")) {
            port = std::stoi(arg.substr(7));
        }
    }
    if (port < 0 || port > 65535) {
        std::cerr << "realworld_http2_server: invalid port " << port << "\n";
        return 1;
    }

    auto users = std::make_shared<realworld::core::InMemoryUserRepository>();
    auto articles = std::make_shared<realworld::core::InMemoryArticleRepository>();

    cpp26_stream::web::Router router;
    realworld::api::register_realworld_routes(router, users, articles);

    cpp26_stream::http2_nghttp2::Http2Server server{router};
    server.start(static_cast<std::uint16_t>(port));
    std::cout << "realworld_http2_server: listening on 127.0.0.1:" << server.bound_port() << "\n";

    server.join();   // runs until stop() (SIGINT/SIGTERM or program exit)
    return 0;
}