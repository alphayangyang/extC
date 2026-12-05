#include <array>
#include <cstdint>
#include <cstdio>
using u32 = std::uint32_t;
using u64 = std::uint64_t;
constexpr u64 N = 1000000;
constexpr u32 val(u64 i) { return static_cast<u32>((i * 2654435761ull + 7ull * 40503ull) % 1000003ull); }
constexpr std::array<u32, N> make() {
    std::array<u32, N> a{};
    for (u64 i = 0; i < N; ++i) a[i] = val(i);
    return a;
}
constexpr auto T = make();
int main() {
    u64 s = 0;
    for (u64 i = 0; i < N; ++i) s += T[i];
    std::printf("%llu\n", (unsigned long long)s);
}
