// SPDX-License-Identifier: MIT
// examples/scalable_app/main_local.cpp — Local scale adapter (Branch B).
//
// One single-threaded taipan::http1::Http1Server on 127.0.0.1:--port (default
// 8080) dispatching the ONE sterile domain (scalable_app::domain). The
// transport adapter owns SIGINT/SIGTERM (Http1Server installs handlers that
// flip its stop flag; the accept loop wakes via SO_RCVTIMEO, join() returns,
// main() exits 0 — graceful shutdown with no handler on the request path).
//
// POSIX socket headers live ONLY inside taipan::http1 (libs/transports/http1);
// this file is a thin adapter: domain.hpp + ~40 lines of wiring.

#include "scalable_app/domain.hpp"

#include "taipan/http1/server.hpp"
#include "taipan/web/router.hpp"

#include <cstdint>
#include <iostream>
#include <string>

int main(int argc, char* argv[])
{
    int port = 8080;
    for (int i = 1; i < argc; ++i) {
        std::string arg{argv[i]};
        if ((arg == "--port" || arg == "-p") && i + 1 < argc) {
            port = std::stoi(argv[++i]);
        } else if (arg.starts_with("--port=") || arg.starts_with("-p=")) {
            port = std::stoi(arg.substr(arg.find('=') + 1));
        }
    }
    if (port < 0 || port > 65535) {
        std::cerr << "scalable_app local: invalid port " << port << "\n";
        return 1;
    }

    taipan::core::Router router;
    scalable_app::domain::register_app_routes(router);

    try {
        taipan::http1::Http1Server server{router};
        server.start(static_cast<std::uint16_t>(port));
        std::cout << "scalable_app local: listening on 127.0.0.1:" << server.bound_port()
                  << " (POST /orders, GET /health, GET /openapi.json)\n"
                  << std::flush;
        server.join();   // runs until stop() (SIGINT/SIGTERM or program exit)
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "scalable_app local: " << e.what() << "\n";
        return 1;
    }
}
