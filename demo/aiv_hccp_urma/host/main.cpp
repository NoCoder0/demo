#include "transfer.h"

namespace {
bool Worker(int rank, const Options& opt, Exchange& exchange)
{
    Device dev{rank, opt};
    Endpoint ep;
    Launch launch;
    bool ok = false;
    try {
        exchange.desc[rank].addr = dev.Open();
        if (opt.mode != "list") {
            ep.Connect(dev, exchange);
            if (opt.mode != "link") Transfer(dev, exchange, ep, launch);
        }
        ok = true;
    } catch (const std::exception& e) {
        exchange.phase.Abort();
        std::fprintf(stderr, "[r%d] %s\n", rank, e.what());
    }
    try {
        launch.Close();
        ep.Close(exchange);
        dev.Close();
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[r%d] cleanup %s\n", rank, e.what());
        UnsafeToRelease("cleanup error");
    }
    return ok;
}
} // namespace

int main(int argc, char** argv)
{
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    try {
        const auto opt = Parse(argc, argv);
        CHECK(aclInit(nullptr));
        Exchange exchange;
        bool peer = false;
        std::thread responder([&] { peer = Worker(1, opt, exchange); });
        bool initiator = Worker(0, opt, exchange);
        responder.join();
        CHECK(aclFinalize());
        Require(peer && initiator, "rank failed");
        std::printf("[PASS] %s devices=%d,%d\n", argv[1], opt.device[0], opt.device[1]);
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[FAIL] %s\n", e.what());
        return 1;
    }
}
