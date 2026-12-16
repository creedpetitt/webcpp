#pragma once

#include <moji/app.h>
#include <moji/config.h>

#include <boost/asio/connect.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>

#include <chrono>
#include <cstdint>
#include <exception>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace moji::test {

namespace net = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
using tcp = net::ip::tcp;

inline std::uint16_t pick_free_port() {
    net::io_context io;
    tcp::acceptor acceptor(io);
    const tcp::endpoint endpoint(net::ip::make_address("127.0.0.1"), 0);
    acceptor.open(endpoint.protocol());
    acceptor.set_option(net::socket_base::reuse_address(true));
    acceptor.bind(endpoint);
    const auto port = acceptor.local_endpoint().port();
    acceptor.close();
    return port;
}

class TestServer {
public:
    explicit TestServer(Config config = Config{})
        : port_(config.port == 0 ? pick_free_port() : config.port),
          app_(finalize_config(std::move(config), port_)) {}

    ~TestServer() {
        stop();
    }

    TestServer(const TestServer&) = delete;
    TestServer& operator=(const TestServer&) = delete;

    App& app() noexcept { return app_; }
    [[nodiscard]] std::uint16_t port() const noexcept { return port_; }

    void start() {
        if (started_) {
            return;
        }
        started_ = true;

        server_thread_ = std::thread([this]() {
            try {
                app_.init();
            } catch (...) {
                start_error_ = std::current_exception();
            }
        });

        wait_until_ready();
    }

    void stop() noexcept {
        app_.stop();
        if (server_thread_.joinable()) {
            server_thread_.join();
        }
    }

private:
    static Config finalize_config(Config config, std::uint16_t port) {
        config.port = port;
        if (config.timeout_seconds == std::chrono::seconds{30}) {
            config.timeout_seconds = std::chrono::seconds{5};
        }
        if (config.shutdown_timeout == std::chrono::seconds{30}) {
            config.shutdown_timeout = std::chrono::seconds{5};
        }
        return config;
    }

    void wait_until_ready() {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{3};
        const tcp::endpoint endpoint(net::ip::make_address("127.0.0.1"), port_);

        while (std::chrono::steady_clock::now() < deadline) {
            if (start_error_) {
                std::rethrow_exception(start_error_);
            }
            if (app_.view_state() == moji::AppState::Stopped) {
                throw std::runtime_error("TestServer stopped before becoming ready");
            }

            net::io_context io;
            tcp::socket socket(io);
            boost::system::error_code ec;
            ec = socket.connect(endpoint, ec);
            if (!ec) {
                ec = socket.close(ec);
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{5});
        }

        stop();
        throw std::runtime_error("Timed out waiting for TestServer to listen");
    }

    std::uint16_t port_;
    App app_;
    std::thread server_thread_;
    std::exception_ptr start_error_;
    bool started_{false};
};

struct HttpRequestOptions {
    http::verb method{http::verb::get};
    std::string target{"/"};
    std::string body{};
    std::string content_type{};
    std::vector<std::pair<std::string, std::string>> headers{};
    bool keep_alive{false};
};

class TestHttpClient {
public:
    explicit TestHttpClient(std::uint16_t port)
        : port_(port), stream_(io_) {
        const tcp::endpoint endpoint(net::ip::make_address("127.0.0.1"), port_);
        stream_.expires_after(std::chrono::seconds{5});
        stream_.connect(endpoint);
    }

    ~TestHttpClient() {
        beast::error_code ec;
        ec = stream_.socket().shutdown(tcp::socket::shutdown_both, ec);
        stream_.close();
    }

    TestHttpClient(const TestHttpClient&) = delete;
    TestHttpClient& operator=(const TestHttpClient&) = delete;

    http::response<http::string_body> send(const HttpRequestOptions& opts) {
        http::request<http::string_body> req{opts.method, opts.target, 11};
        req.set(http::field::host, "127.0.0.1:" + std::to_string(port_));
        req.keep_alive(opts.keep_alive);
        if (!opts.content_type.empty()) {
            req.set(http::field::content_type, opts.content_type);
        }
        for (const auto& [name, value] : opts.headers) {
            req.set(name, value);
        }
        if (!opts.body.empty()) {
            req.body() = opts.body;
            req.prepare_payload();
        } else if (opts.method == http::verb::post || opts.method == http::verb::put) {
            req.prepare_payload();
        }

        stream_.expires_after(std::chrono::seconds{5});
        http::write(stream_, req);

        http::response_parser<http::string_body> parser;
        if (opts.method == http::verb::head) {
            parser.skip(true);
        }
        http::read(stream_, buffer_, parser);
        return parser.release();
    }

private:
    std::uint16_t port_;
    net::io_context io_;
    beast::tcp_stream stream_;
    beast::flat_buffer buffer_;
};

inline http::response<http::string_body> send_request(
    std::uint16_t port,
    const HttpRequestOptions& opts) {
    TestHttpClient client(port);
    return client.send(opts);
}

} // namespace moji::test
