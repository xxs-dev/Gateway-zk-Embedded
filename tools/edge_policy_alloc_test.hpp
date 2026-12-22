#pragma once
#include <iostream>
#include <cstdlib>
#include <new>
#define CHECK(x) do { if (!(x)) { std::cerr<<"失败行 "<<__LINE__<<'\n'; std::exit(1); } } while(false)

static thread_local unsigned allocations=0;
extern "C" void* __real_malloc(std::size_t);
extern "C" void* __wrap_malloc(std::size_t n) {
    ++allocations;
    return __real_malloc(n);
}
void* operator new(std::size_t n) {
    ++allocations;
    if (void* p=__real_malloc(n ? n : 1)) return p;
    throw std::bad_alloc();
}
void* operator new[](std::size_t n) { return ::operator new(n); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p,std::size_t) noexcept { std::free(p); }
void operator delete[](void* p,std::size_t) noexcept { std::free(p); }

