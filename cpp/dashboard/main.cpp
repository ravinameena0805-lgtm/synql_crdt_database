// Synql dashboard: a small web server around DashboardState.
//   ./build/dashboard [--port 8080] [--replicas A,B,C] [--schema contest|shop] [--atomic]
//                     [--host 127.0.0.1] [--web-dir path/to/dashboard/web]
#include "dashboard_state.hpp"

#include <httplib.h>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>

#ifndef SYNQL_WEB_DIR
#define SYNQL_WEB_DIR ""
#endif

namespace fs = std::filesystem;
using namespace synql_dashboard;

namespace {

std::atomic<bool> g_stop{false};
extern "C" void on_signal(int) { g_stop = true; }

struct Options {
    std::string host = "127.0.0.1";
    int port = 8080;
    Config cfg;
    std::string web_dir;
};

void usage() {
    std::cout << "Usage: dashboard [options]\n"
                 "  --port N          port to listen on (default 8080)\n"
                 "  --host ADDR       address to bind (default 127.0.0.1 = this computer only)\n"
                 "  --replicas LIST   replica ids, 2-8, e.g. A,B,C (default A,B)\n"
                 "  --schema NAME     contest (default) or shop\n"
                 "  --atomic          enable the atomic_txn policy\n"
                 "  --web-dir DIR     folder with index.html (default: dashboard/web of this project)\n";
}

bool parse_args(int argc, char** argv, Options& o) {
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&](const char* what) -> const char* {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for " << what << "\n";
                return nullptr;
            }
            return argv[++i];
        };
        if (a == "--help" || a == "-h") {
            usage();
            return false;
        } else if (a == "--port") {
            const char* v = next("--port");
            if (!v) return false;
            o.port = std::atoi(v);
            if (o.port < 1 || o.port > 65535) {
                std::cerr << "Invalid port '" << v << "'\n";
                return false;
            }
        } else if (a == "--host") {
            const char* v = next("--host");
            if (!v) return false;
            o.host = v;
        } else if (a == "--replicas") {
            const char* v = next("--replicas");
            if (!v) return false;
            o.cfg.replicas = parse_replica_ids(v);
        } else if (a == "--schema") {
            const char* v = next("--schema");
            if (!v) return false;
            o.cfg.schema = v;
        } else if (a == "--atomic") {
            o.cfg.atomic = true;
        } else if (a == "--web-dir") {
            const char* v = next("--web-dir");
            if (!v) return false;
            o.web_dir = v;
        } else {
            std::cerr << "Unknown option '" << a << "'\n";
            usage();
            return false;
        }
    }
    return true;
}

// The folder holding index.html: --web-dir, else the source tree this binary was built from, else ./dashboard/web
std::string find_web_dir(const std::string& requested) {
    const std::string candidates[] = {requested, SYNQL_WEB_DIR, "dashboard/web", "../dashboard/web"};
    for (const auto& c : candidates) {
        if (!c.empty() && fs::exists(fs::path(c) / "index.html")) return fs::absolute(c).string();
    }
    return "";
}

} // namespace

int main(int argc, char** argv) {
    Options opt;
    if (!parse_args(argc, argv, opt)) return 1;

    const std::string web_dir = find_web_dir(opt.web_dir);
    if (web_dir.empty()) {
        std::cerr << "Cannot find the dashboard web files (index.html).\n"
                     "Run the program from the project folder or pass --web-dir <path to dashboard/web>.\n";
        return 1;
    }

    std::unique_ptr<DashboardState> dash;
    try {
        dash = std::make_unique<DashboardState>(opt.cfg);
    } catch (const std::exception& e) {
        std::cerr << "Cannot start: " << e.what() << "\n";
        return 1;
    }

    std::mutex mtx; // one request at a time: the replicas are plain SQLite connections
    httplib::Server svr;
    svr.set_payload_max_length(1024 * 1024);

    // Malformed JSON, wrong field types, ... -> a JSON error the page can show instead of a crash
    svr.set_exception_handler([](const httplib::Request&, httplib::Response& res, std::exception_ptr ep) {
        std::string what = "unknown error";
        try {
            if (ep) std::rethrow_exception(ep);
        } catch (const std::exception& e) {
            what = e.what();
        } catch (...) {
        }
        res.status = 400;
        res.set_header("Cache-Control", "no-store");
        res.set_content(dump_json(json{{"error", what}}), "application/json");
    });

    auto reply = [](httplib::Response& res, const json& j) {
        res.set_header("Cache-Control", "no-store");
        res.set_content(dump_json(j), "application/json");
    };

    svr.Get("/api/state", [&](const httplib::Request&, httplib::Response& res) {
        std::lock_guard<std::mutex> lock(mtx);
        reply(res, dash->state());
    });

    auto post = [&](const char* path, json (DashboardState::*fn)(const json&)) {
        svr.Post(path, [&, fn](const httplib::Request& req, httplib::Response& res) {
            const json body = req.body.empty() ? json::object() : json::parse(req.body);
            if (!body.is_object()) throw std::invalid_argument("A JSON object is expected.");
            std::lock_guard<std::mutex> lock(mtx);
            reply(res, ((*dash).*fn)(body));
        });
    };
    post("/api/config", &DashboardState::configure);
    post("/api/replica", &DashboardState::add_replica);
    post("/api/sql", &DashboardState::run_sql);
    post("/api/sync", &DashboardState::sync);
    post("/api/scenario", &DashboardState::load_scenario);
    post("/api/reset", &DashboardState::reset);

    httplib::Headers no_cache;
    no_cache.emplace("Cache-Control", "no-cache");
    if (!svr.set_mount_point("/", web_dir, no_cache)) {
        std::cerr << "Cannot serve the web files from " << web_dir << "\n";
        return 1;
    }

    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);
    std::thread watcher([&] { // Ctrl+C: stop the server so the temporary databases get cleaned up
        while (!g_stop) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        svr.stop();
    });

    std::cout << "Synql dashboard: http://" << (opt.host == "0.0.0.0" ? "localhost" : opt.host) << ":" << opt.port << "\n"
              << "Replicas: ";
    for (const auto& id : dash->config().replicas) std::cout << id << " ";
    std::cout << "(schema: " << dash->config().schema << ")\nPress Ctrl+C to stop.\n";
    if (opt.host != "127.0.0.1" && opt.host != "localhost") {
        std::cout << "WARNING: the dashboard runs arbitrary SQL; anyone who can reach " << opt.host << ":" << opt.port
                  << " can use it.\n";
    }

    // listen() blocks; it returns true after a normal stop() and false if it could not bind or accept
    const bool ok = svr.listen(opt.host, opt.port);
    const bool stopped_by_user = g_stop.load();
    g_stop = true;
    watcher.join();
    if (!ok && !stopped_by_user) {
        std::cerr << "Failed to listen on " << opt.host << ":" << opt.port << " (is the port already in use? try --port 8081)\n";
        return 1;
    }
    std::cout << "\nStopped.\n";
    return 0;
}
