#pragma once
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <random>
#include "plan.h"

namespace h2d {
inline void Check(int rc, const char* api)
{
    if (rc) throw std::runtime_error(std::string(api) + " failed, rc=" + std::to_string(rc));
}

// Never unwind past a live DMA, an outstanding HCCP request or a failed detach.
[[noreturn]] inline void Stop(const char* reason, int rc = 0)
{
    std::fprintf(stderr, "[FAIL] %s rc=%d. Skipping manual teardown of potentially live resources.\n",
                 reason, rc);
    std::fflush(nullptr);
    std::_Exit(2);
}

inline void MustFinish(int rc, const char* api)
{
    if (rc) Stop(api, rc);
}

template<class T>
inline T* Handle(T* ptr, const char* api)
{
    if (ptr == nullptr) {
        const int error = errno;
        throw std::runtime_error(std::string(api) + " failed, errno=" + std::to_string(error));
    }
    return ptr;
}

inline std::string Address(const void* raw)
{
    char buf[INET6_ADDRSTRLEN]{};
    Require(inet_ntop(AF_INET6, raw, buf, sizeof(buf)) != nullptr, "cannot format EID");
    return buf;
}

inline uint32_t Token()
{
    return std::random_device{}();
}
} // namespace h2d

#define H2D_CHECK(call) ::h2d::Check((call), #call)
#define H2D_FINISH(call) ::h2d::MustFinish((call), #call)
#define H2D_HANDLE(call) ::h2d::Handle((call), #call)
