#include <cassert>
#include <initializer_list>

#include "host/device.h"

namespace {
Options ParseArgs(std::initializer_list<const char*> arguments)
{
    return Parse(static_cast<int>(arguments.size()), arguments.begin());
}

template <class Operation>
void ExpectFailure(Operation operation)
{
    try {
        operation();
    } catch (const std::runtime_error&) {
        return;
    }
    throw std::runtime_error("expected invalid arguments or EID lookup to fail");
}
} // namespace

int main()
{
    assert(ParseArgs({"demo", "list", "0", "1"}).mode == "list");
    ExpectFailure([] { ParseArgs({"demo", "list", "0", "1", "::1", "::2"}); });
    for (const auto* mode : {"link", "read4k", "write4k", "read", "write"}) {
        ExpectFailure([&] { ParseArgs({"demo", mode, "0", "1"}); });
        ExpectFailure([&] { ParseArgs({"demo", mode, "0", "1", "::1"}); });
        ExpectFailure([&] { ParseArgs({"demo", mode, "0", "1", "bad", "::2"}); });
        ExpectFailure([&] { ParseArgs({"demo", mode, "0", "1", "::1", "bad"}); });
        assert(ParseArgs({"demo", mode, "0", "1", "::1", "::2"}).cores == 1);
    }
    ExpectFailure([] { ParseArgs({"demo", "read", "0", "1", "2", "8192", "128"}); });
    ExpectFailure([] { ParseArgs({"demo", "write4k", "0", "1", "::1", "::2", "2"}); });
    ExpectFailure([] { ParseArgs({"demo", "link", "0", "1", "::1", "::2", "2", "8"}); });
    assert(ParseArgs({"demo", "link", "0", "1", "::1", "::2", "2"}).cores == 2);

    const auto options = ParseArgs({"demo", "read", "1", "0", "2001:0db8:0:0:0:0:0:1", "2001:db8::2",
                                    "2", "8192", "128"});
    assert(options.cores == 2 && options.blocks == 8192 && options.batch == 128);
    assert(options.device[0] == 1 && EidString(options.eid[0]) == "2001:db8::1");
    assert(options.device[1] == 0 && EidString(options.eid[1]) == "2001:db8::2");
    HccpDevEidInfo first{}, second{};
    first.eid = options.eid[0];
    first.eidIndex = 23;
    second.eid = options.eid[1];
    second.eidIndex = 17;
    const Device initiator{0, options}, responder{1, options};
    assert(initiator.LookupEid({second, first}).eidIndex == 23);
    assert(responder.LookupEid({second, first}).eidIndex == 17);
    ExpectFailure([&] { initiator.LookupEid({second}); });
    ExpectFailure([&] { responder.LookupEid({second, second}); });
    std::puts("[PASS] explicit EID arguments and device-local index lookup");
}
