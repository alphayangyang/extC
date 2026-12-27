#include <cstdint>
#include <cstdio>
KIND std::uint64_t fib(std::int64_t n) {
    std::uint64_t a = 0, b = 1;
    for (std::int64_t i = 0; i < n; ++i) {
        auto next = a + b;
        a = b;
        b = next;
    }
    return a;
}
constexpr auto result = fib(1000000);
int main() { std::printf("%llu\n", (unsigned long long)result); }
