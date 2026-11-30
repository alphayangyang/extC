# bench/threads —— 通用并发（nursery / spawn / chan）的下限

> 本文件由 `bench/threads/run.sh` 生成，**别手改**；重跑写数字请跑它。

## 机器与口径

| 项 | 值 |
|---|---|
| CPU | `Intel(R) Core(TM) Ultra 9 275HX` |
| 内核 | `6.18.58.1-microsoft-standard-WSL2` |
| nproc | `24` |
| C 编译器 | `cc (Ubuntu 15.2.0-16ubuntu1) 15.2.0` |
| extC 前端 | `./build/extc` |
| 钉核 | 单任务臂 `2` · 4 生产者臂 `2-5` |
| RUNS（取 best） | `5` |

形状与判据见 SPEC.md：spawn+join 是一个空任务的往返；通道是 4 个任务各 25 万条进同一个
容量 1024 的通道、主线程全部取走；计时是程序内的单调钟，只包住要量的那段。

## 结果

| 判据 | 下限 | 实测 | 判定 |
|---|---:|---:|---|
| spawn + join 往返 | < 100 µs | 13.63 µs | PASS |
| 4 线程 1M 条 i64 消息 | > 1 M/s | 4.61 M/s（217.1 ms） | PASS |
| 无泄漏（10,000 任务 + 1,000,000 条消息） | LSan 干净 | 峰值 RSS 5884 KB | PASS |
| 确定性 | 20 次 stdout 逐字节相同 | sum=499999500000 | PASS |

原始输出（每轮的 total_ns 与 RSS）在 `build/threads/raw.txt`，不入库。
