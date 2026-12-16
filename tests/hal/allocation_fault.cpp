#include <cstdlib>
#include <new>
#include <utility>

// 只在测试进程的当前线程触发一次，其他线程分配不受影响。
namespace {
thread_local bool failNext = false;
}

namespace hal_test {
void failNextAllocation() { failNext = true; }
}

void* operator new(std::size_t size) {
    if (std::exchange(failNext, false)) throw std::bad_alloc();
    if (auto* block = std::malloc(size ? size : 1)) return block;
    throw std::bad_alloc();
}

void operator delete(void* block) noexcept { std::free(block); }
void operator delete(void* block, std::size_t) noexcept { std::free(block); }
