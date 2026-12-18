#include <moji/app.h>

#include <exception>
#include <filesystem>
#include <iostream>

int main(int argc, char* argv[]) {
    if (argc > 2) {
        std::cerr << "Usage: " << argv[0] << " [public-directory]\n";
        return 1;
    }

    try {
        namespace fs = std::filesystem;
        const auto public_root = fs::canonical(argc == 2
            ? fs::path{argv[1]}
            : fs::absolute(argv[0]).parent_path() / "public");
        auto config = moji::ConfigBuilder().port(8084).threads(4).build();
        moji::App app{config};

        app.use([](moji::Context& ctx, moji::Next next)-> moji::Async<void> {
            ctx.response().header("X-Example", "static-files");
            co_await next();
        });
        app.use(moji::static_files("/assets", public_root));

        app.get("/", [](moji::Context& ctx) {
            ctx.response().redirect("/assets/");
        });
        app.get("/api/info", [workers = config.threads](moji::Context&) {
            return moji::Json{
                {"framework", "moji"}, {"workers", workers},
                {"execution_model", "PerWorker"}, {"assets", "file-backed"}
            };
        });
        app.get("/health", [](moji::Context&) { return "ok\n"; });

        std::cout << "Static files: http://localhost:8084/assets/\n"
                  << "Public directory: " << public_root << '\n';
        app.init();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
