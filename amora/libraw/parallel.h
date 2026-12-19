#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <exception>
#include <mutex>
#include <system_error>
#include <thread>

namespace qview {

inline constexpr int maxLanes = 4;

inline int laneCount(int count)
{
    return std::clamp(int(std::thread::hardware_concurrency()), 1, std::clamp(count, 1, maxLanes));
}

template<class Work>
void parallelRaw(int lanes, int count, Work work)
{
    std::atomic_int next{};
    std::array<std::exception_ptr, maxLanes> errors{};
    const auto run = [&](int lane) {
        try {
            for (;;) {
                const int index = next.fetch_add(1, std::memory_order_relaxed);
                if (index >= count)
                    break;
                work(index, lane);
            }
        } catch (...) {
            errors[std::size_t(lane)] = std::current_exception();
            next.store(count, std::memory_order_relaxed);
        }
    };
    try {
        std::array<std::jthread, maxLanes - 1> helpers;
        for (int i = 1; i < lanes; ++i)
            helpers[std::size_t(i - 1)] = std::jthread(run, i);
        run(0);
    } catch (const std::system_error&) {
        throw std::bad_alloc();
    }
    for (const auto& error : errors)
        if (error)
            std::rethrow_exception(error);
}

}
