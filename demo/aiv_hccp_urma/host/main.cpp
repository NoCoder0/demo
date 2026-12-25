#include "transfer.h"

namespace {
bool Worker(int rank, const Options& opt, Exchange& exchange)
{
    Device device{rank, opt};
    Endpoint endpoint;
    Launch launch;
    bool success = false;
    try {
        device.Open();
        const auto entries = device.EnumerateEids();
        if (opt.mode == "list") {
            device.PrintEids(entries);
        } else {
            exchange.desc[rank].addr = device.LookupEid(entries);
            exchange.phase.Wait(); // Validate both manual EIDs before either worker opens an RA context.
            endpoint.Connect(device, exchange);
            if (opt.mode != "link") Transfer(device, exchange, endpoint, launch);
        }
        success = true;
    } catch (const std::exception& error) {
        exchange.phase.Abort();
        std::fprintf(stderr, "[r%d] %s\n", rank, error.what());
    }
    try {
        launch.Close();
        endpoint.Close(exchange);
        device.Close();
    } catch (const std::exception& error) {
        std::fprintf(stderr, "[r%d] cleanup %s\n", rank, error.what());
        UnsafeToRelease("cleanup error");
    }
    return success;
}
} // namespace

int main(int argc, char** argv)
{
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    try {
        const auto opt = Parse(argc, argv);
        CHECK(aclInit(nullptr));
        Exchange exchange;
        bool responderOk = false;
        std::thread responder([&] { responderOk = Worker(1, opt, exchange); });
        bool initiatorOk = Worker(0, opt, exchange);
        responder.join();
        CHECK(aclFinalize());
        Require(responderOk && initiatorOk, "rank failed");
        std::printf("[PASS] %s devices=%d,%d\n", argv[1], opt.device[0], opt.device[1]);
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "[FAIL] %s\n", error.what());
        return 1;
    }
}
