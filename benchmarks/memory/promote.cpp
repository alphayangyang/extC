// GC v2 形状 G1 promote —— C++ 自然写法。
// 与 src/promote.extc 同算法 / 同 LCG / 同求值顺序，stdout 必须逐字节一致。
//
// 数据结构：手写单向链节点；长命表 = 65536 槽的定长数组（std::vector 只按下标读写，不当动态容器用）。
//   naive  (-DPROMOTE_NAIVE)  ：短命链不 delete，生死交给 GC 语义 —— 按"有 GC 的语言"的习惯写。
//   careful(-DPROMOTE_CAREFUL)：每轮把当轮的九节点短命链显式 delete（尾端读回之后，下一轮即垃圾），
//                               并 delete 被提升节点替换掉的槽内旧节点。
//   只有内存纪律不同，算法 / LCG / 求值顺序 / stdout 完全相同。
//
// 构建：g++ -O2 -std=c++17 -DPROMOTE_NAIVE   src/promote.cpp -o b/promote.cpp.bin
//       g++ -O2 -std=c++17 -DPROMOTE_CAREFUL src/promote.cpp -o b/promote.cpp_careful.bin
#include <cstdint>
#include <cstdio>
#include <vector>

namespace {

constexpr int64_t MASK = 4611686018427387903LL;  // 2^62-1
constexpr int64_t TABLE = 65536;
constexpr int64_t SHORT = 9;
constexpr int64_t EVERY = 10;
constexpr int64_t WALKCAP = 8;

int64_t gstate = 1;

int64_t nxt() {
    gstate = (gstate * 1103515245 + 12345) & 2147483647;
    return gstate;
}

// 逐字符解析，遇非数字停（与 extC 参考实现同上限）。
int64_t parseI64(const char* s) {
    int64_t v = 0;
    for (const char* p = s; *p != '\0'; ++p) {
        if (*p < '0' || *p > '9') break;
        v = v * 10 + (*p - '0');
    }
    return v;
}

struct Node {
    int64_t k = 0;
    int64_t v = 0;
    Node* next = nullptr;
};

#if defined(PROMOTE_CAREFUL) || defined(PROMOTE_FAIR)
// 防消解：-O2 可能把「new 完立刻 delete」整对对消掉，这条臂就不再分配，
// 计时与峰值都会虚假变好。释放前先把指针写进这个只写不读的 volatile 槽，分配因此不可省
// （采用「把最近一次的头存进全局/静态槽」）。槽本身不参与任何输出。
void* volatile g_freeSink = nullptr;
#endif

} // namespace

int main(int argc, char** argv) {
    int64_t n = 5000000;
    int64_t sd = 20261013;
    if (argc > 1) n = parseI64(argv[1]);
    if (argc > 2) sd = parseI64(argv[2]);
    gstate = sd & 2147483647;

    std::vector<Node*> table(TABLE, nullptr);  // 长命表：65536 槽，全空
    int64_t sum = 0, walksum = 0, live = 0, tailv = 0;
    for (int64_t i = 0; i < n; ++i) {
        Node* head = nullptr;
        for (int64_t j = 0; j < SHORT; ++j) {
            Node* s = new Node;             // 短命节点：下一轮即垃圾
            s->k = i * SHORT + j;
            s->v = nxt() % 1000;
            s->next = head;
            head = s;
            sum = (sum + s->v) & MASK;
        }
        tailv = head->v;                    // 尾端读回：防优化器消掉分配
#if defined(PROMOTE_CAREFUL) || defined(PROMOTE_FAIR)
        // careful 臂：当轮的九节点链只在本轮被读一次，此后再无人引用，当场沿 next 释放。
        // g_freeSink 让分配不可被 -O2 对消，它不参与任何输出。
        while (head != nullptr) {
            Node* next = head->next;
            g_freeSink = head;
            delete head;
            head = next;
        }
#endif
        if (i % EVERY == 0) {
            Node* p = new Node;             // 提升到长命表
            p->k = i;
            p->v = nxt() % 1000;
            const int64_t b = i % TABLE;
            Node* old = table[b];           // 命中槽位的旧节点：文档语义是替换它
            table[b] = p;
            if (old == nullptr) {
                ++live;                     // live = 当前占用的槽数（≤ 65536，有界）
            }
#if defined(PROMOTE_CAREFUL) || defined(PROMOTE_FAIR)
            if (old != nullptr) {
                g_freeSink = old;           // 防消解：分配/释放不可被 -O2 对消
                delete old;                 // careful 档：被替换的节点立即释放
            }
#endif
        }
        const int64_t b2 = (i * 40503) % TABLE;
        Node* c = table[b2];
        int64_t cnt = 0;
        while (c != nullptr && cnt < WALKCAP) {
            walksum = (walksum + c->v) & MASK;
            c = c->next;
            ++cnt;
        }
    }
    std::printf("rounds=%lld promoted=%lld walksum=%lld sum=%lld tailv=%lld\n",
                (long long)n, (long long)live, (long long)walksum, (long long)sum, (long long)tailv);
    std::printf("table=65536 short=9 every=10 walkcap=8\n");
    return 0;
}
