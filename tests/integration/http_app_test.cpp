#include <gtest/gtest.h>

#include "test_server.h"

#include <moji/exceptions.h>
#include <moji/json.h>
#include <moji/middleware.h>

#include <boost/asio/post.hpp>
#include <boost/asio/this_coro.hpp>
#include <boost/asio/use_awaitable.hpp>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace {

namespace fs = std::filesystem;
namespace http = boost::beast::http;

struct ItemStore {
    std::mutex mutex;
    int next_id{1};
    std::unordered_map<int, std::string> items;
};

class HttpAppIntegrationTest : public ::testing::Test {
protected:
    static void SetUpTestSuite() {
        auto store = std::make_shared<ItemStore>();
        const auto cfg = moji::ConfigBuilder{}
            .port(0)
            .server_name("moji-integration/1.0")
            .build();
        server_ = std::make_unique<moji::test::TestServer>(cfg);

        auto& app = server_->app();

        app.use([](moji::Context& ctx, moji::Next next) -> moji::Async<void> {
            ctx.response().header("X-Middleware", "applied");
            if (ctx.request().path() == "/blocked") {
                ctx.response().forbidden("blocked by middleware");
                co_return;
            }
            co_await next();
        });

        app.get("/health", [](moji::Context&) -> std::string {
            return "ok";
        });

        app.post("/items", [store](moji::Context& ctx) {
            const auto body = ctx.request().json();
            const auto name = body["name"].as<std::string>();
            int id = 0;
            {
                std::lock_guard lock(store->mutex);
                id = store->next_id++;
                store->items.emplace(id, name);
            }
            ctx.response()
                .created("/items/" + std::to_string(id))
                .json(moji::Json{{"id", id}, {"name", name}});
        });

        app.get("/items/:id", [store](moji::Context& ctx) -> moji::Async<moji::Json> {
            const int id = ctx.request().param<int>("id");
            const bool detail = ctx.request().query_or<bool>("detail", false);

            auto executor = co_await boost::asio::this_coro::executor;
            co_await boost::asio::post(executor, boost::asio::use_awaitable);

            std::string name;
            {
                std::lock_guard lock(store->mutex);
                const auto it = store->items.find(id);
                if (it == store->items.end()) {
                    throw moji::NotFound("Item not found");
                }
                name = it->second;
            }
            co_return moji::Json{{"id", id}, {"name", name}, {"detail", detail}};
        });

        app.put("/items/:id", [store](moji::Context& ctx) {
            const int id = ctx.request().param<int>("id");
            const auto name = ctx.request().json()["name"].as<std::string>();

            std::lock_guard lock(store->mutex);
            const auto it = store->items.find(id);
            if (it == store->items.end()) {
                throw moji::NotFound("Item not found");
            }
            it->second = name;
            ctx.response().json(moji::Json{{"id", id}, {"name", name}});
        });

        app.del("/items/:id", [store](moji::Context& ctx) {
            const int id = ctx.request().param<int>("id");
            std::lock_guard lock(store->mutex);
            if (store->items.erase(id) == 0) {
                throw moji::NotFound("Item not found");
            }
            ctx.response().no_content();
        });

        app.get("/blocked", [](moji::Context&) -> std::string {
            return "unreachable";
        });

        app.get("/explode", [](moji::Context&) -> std::string {
            throw std::runtime_error("boom");
        });

        server_->start();
    }

    static void TearDownTestSuite() {
        server_.reset();
    }

    static std::uint16_t port() {
        return server_->port();
    }

    static inline std::unique_ptr<moji::test::TestServer> server_;
};

TEST_F(HttpAppIntegrationTest, SupportsGetPostPutAndDeleteCrudRoundTrip) {
    const auto health = moji::test::send_request(port(), {
        .method = http::verb::get,
        .target = "/health"
    });
    EXPECT_EQ(health.result(), http::status::ok);
    EXPECT_EQ(health.body(), "ok");
    EXPECT_EQ(health[http::field::server], "moji-integration/1.0");
    EXPECT_EQ(health["X-Middleware"], "applied");

    const auto created = moji::test::send_request(port(), {
        .method = http::verb::post,
        .target = "/items",
        .body = R"({"name":"widget"})",
        .content_type = "application/json"
    });
    EXPECT_EQ(created.result(), http::status::created);
    EXPECT_EQ(created[http::field::location], "/items/1");
    const auto created_json = moji::Json::parse(created.body());
    ASSERT_TRUE(created_json.has_value());
    EXPECT_EQ((*created_json)["id"].as<int>(), 1);
    EXPECT_EQ((*created_json)["name"].as<std::string>(), "widget");

    const auto fetched = moji::test::send_request(port(), {
        .method = http::verb::get,
        .target = "/items/1?detail=yes"
    });
    EXPECT_EQ(fetched.result(), http::status::ok);
    const auto fetched_json = moji::Json::parse(fetched.body());
    ASSERT_TRUE(fetched_json.has_value());
    EXPECT_EQ((*fetched_json)["name"].as<std::string>(), "widget");
    EXPECT_TRUE((*fetched_json)["detail"].as<bool>());

    const auto updated = moji::test::send_request(port(), {
        .method = http::verb::put,
        .target = "/items/1",
        .body = R"({"name":"gadget"})",
        .content_type = "application/json"
    });
    EXPECT_EQ(updated.result(), http::status::ok);
    const auto updated_json = moji::Json::parse(updated.body());
    ASSERT_TRUE(updated_json.has_value());
    EXPECT_EQ((*updated_json)["name"].as<std::string>(), "gadget");

    const auto deleted = moji::test::send_request(port(), {
        .method = http::verb::delete_,
        .target = "/items/1"
    });
    EXPECT_EQ(deleted.result(), http::status::no_content);
    EXPECT_TRUE(deleted.body().empty());

    const auto missing = moji::test::send_request(port(), {
        .method = http::verb::get,
        .target = "/items/1"
    });
    EXPECT_EQ(missing.result(), http::status::not_found);
}

TEST_F(HttpAppIntegrationTest, MiddlewareShortCircuitsAndHeadOmitsBody) {
    const auto blocked = moji::test::send_request(port(), {
        .method = http::verb::get,
        .target = "/blocked"
    });
    EXPECT_EQ(blocked.result(), http::status::forbidden);
    EXPECT_EQ(blocked["X-Middleware"], "applied");

    // Ordinary app.get() routes do not auto-match HEAD; HttpSession still omits the 404 body.
    const auto head_res = moji::test::send_request(port(), {
        .method = http::verb::head,
        .target = "/health"
    });
    EXPECT_EQ(head_res.result(), http::status::not_found);
    EXPECT_FALSE(head_res[http::field::content_length].empty());
    EXPECT_TRUE(head_res.body().empty());
}

TEST_F(HttpAppIntegrationTest, MapsBadInputNotFoundAndInternalErrors) {
    const auto bad_param = moji::test::send_request(port(), {
        .method = http::verb::get,
        .target = "/items/not-an-int"
    });
    EXPECT_EQ(bad_param.result(), http::status::bad_request);

    const auto bad_json = moji::test::send_request(port(), {
        .method = http::verb::post,
        .target = "/items",
        .body = "{broken",
        .content_type = "application/json"
    });
    EXPECT_EQ(bad_json.result(), http::status::bad_request);

    const auto not_found = moji::test::send_request(port(), {
        .method = http::verb::get,
        .target = "/does-not-exist"
    });
    EXPECT_EQ(not_found.result(), http::status::not_found);

    const auto boom = moji::test::send_request(port(), {
        .method = http::verb::get,
        .target = "/explode"
    });
    EXPECT_EQ(boom.result(), http::status::internal_server_error);
    const auto boom_json = moji::Json::parse(boom.body());
    ASSERT_TRUE(boom_json.has_value());
    EXPECT_EQ((*boom_json)["message"].as<std::string>(), "Internal Server Error");
}

TEST_F(HttpAppIntegrationTest, ReusesKeepAliveConnectionsAndClosesOnRequest) {
    moji::test::TestHttpClient client(port());

    const auto first = client.send({
        .method = http::verb::get,
        .target = "/health",
        .keep_alive = true
    });
    EXPECT_EQ(first.result(), http::status::ok);
    EXPECT_EQ(first.body(), "ok");
    EXPECT_TRUE(first.keep_alive());

    const auto second = client.send({
        .method = http::verb::get,
        .target = "/health",
        .keep_alive = true
    });
    EXPECT_EQ(second.result(), http::status::ok);
    EXPECT_EQ(second.body(), "ok");
    EXPECT_TRUE(second.keep_alive());

    const auto third = client.send({
        .method = http::verb::get,
        .target = "/health",
        .keep_alive = false
    });
    EXPECT_EQ(third.result(), http::status::ok);
    EXPECT_FALSE(third.keep_alive());
    EXPECT_EQ(third[http::field::connection], "close");
}

TEST(StaticFilesIntegrationTest, ServesStaticFilesAndRedirectsDirectoriesOverHttp) {
    const auto unique = std::to_string(
        std::chrono::steady_clock::now().time_since_epoch().count());
    const fs::path root = fs::temp_directory_path() / ("moji_http_static_" + unique);
    fs::create_directories(root / "docs");
    {
        std::ofstream(root / "hello.txt") << "hello static";
        std::ofstream(root / "docs" / "index.html") << "<h1>Docs</h1>";
        std::ofstream(root / ".env") << "SECRET=1";
    }

    struct Cleanup {
        fs::path dir;
        ~Cleanup() {
            std::error_code ec;
            fs::remove_all(dir, ec);
        }
    } cleanup{root};

    moji::test::TestServer server;
    server.app().use(moji::static_files("/assets", root));
    server.app().get("/manual", [root](moji::Context& ctx) {
        ctx.response()
            .header("Content-Type", "text/plain")
            .file((root / "hello.txt").string());
    });
    server.start();

    const auto file_res = moji::test::send_request(server.port(), {
        .method = http::verb::get,
        .target = "/assets/hello.txt"
    });
    EXPECT_EQ(file_res.result(), http::status::ok);
    EXPECT_EQ(file_res.body(), "hello static");
    EXPECT_EQ(file_res[http::field::content_type], "text/plain; charset=utf-8");
    EXPECT_EQ(file_res["X-Content-Type-Options"], "nosniff");

    const auto head_file_res = moji::test::send_request(server.port(), {
        .method = http::verb::head,
        .target = "/assets/hello.txt"
    });
    EXPECT_EQ(head_file_res.result(), http::status::ok);
    EXPECT_EQ(head_file_res[http::field::content_length], "12");
    EXPECT_TRUE(head_file_res.body().empty());

    const auto redirect_res = moji::test::send_request(server.port(), {
        .method = http::verb::get,
        .target = "/assets/docs"
    });
    EXPECT_EQ(redirect_res.result(), http::status::moved_permanently);
    EXPECT_EQ(redirect_res[http::field::location], "/assets/docs/");

    const auto index_res = moji::test::send_request(server.port(), {
        .method = http::verb::get,
        .target = "/assets/docs/"
    });
    EXPECT_EQ(index_res.result(), http::status::ok);
    EXPECT_EQ(index_res.body(), "<h1>Docs</h1>");

    const auto dot_res = moji::test::send_request(server.port(), {
        .method = http::verb::get,
        .target = "/assets/.env"
    });
    EXPECT_EQ(dot_res.result(), http::status::forbidden);

    const auto manual_res = moji::test::send_request(server.port(), {
        .method = http::verb::get,
        .target = "/manual"
    });
    EXPECT_EQ(manual_res.result(), http::status::ok);
    EXPECT_EQ(manual_res.body(), "hello static");
}

TEST(ExecutionModelIntegrationTest, ServesConcurrentRequestsAcrossBothModels) {
    for (const auto model : {
             moji::ExecutionModel::PerWorker,
             moji::ExecutionModel::SharedContext}) {
        const auto cfg = moji::ConfigBuilder{}
            .port(0)
            .threads(2)
            .execution_model(model)
            .build();
        moji::test::TestServer server(cfg);

        std::atomic<int> count{0};
        server.app().get("/ping/:n", [&count](moji::Context& ctx) {
            ++count;
            return moji::Json{{"n", ctx.request().param<int>("n")}};
        });
        server.start();

        std::vector<std::thread> clients;
        std::atomic<int> successes{0};
        for (int i = 0; i < 4; ++i) {
            clients.emplace_back([&, i]() {
                for (int j = 0; j < 5; ++j) {
                    const int val = i * 10 + j;
                    const auto res = moji::test::send_request(server.port(), {
                        .method = http::verb::get,
                        .target = "/ping/" + std::to_string(val)
                    });
                    if (res.result() == http::status::ok) {
                        const auto parsed = moji::Json::parse(res.body());
                        if (parsed && (*parsed)["n"].as<int>() == val) {
                            ++successes;
                        }
                    }
                }
            });
        }
        for (auto& t : clients) {
            t.join();
        }

        EXPECT_EQ(count.load(), 20);
        EXPECT_EQ(successes.load(), 20);
    }
}

} // namespace
