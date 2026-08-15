# WiscKey-LSM

> **High-Performance Key-Value Storage Engine in Modern C++**

[![Standard](https://img.shields.io/badge/C%2B%2B-17%2F20-blue.svg)](https://en.wikipedia.org/wiki/C%2B%2B#Standardization)
[![Platform](https://img.shields.io/badge/Platform-Linux%20%7C%20WSL2-orange.svg)]()
[![License](https://img.shields.io/badge/License-MIT-green.svg)](LICENSE)

`WiscKey-LSM` 是一个基于 **LSM-Tree** 与 **WiscKey 键值分离架构** 的高性能单机嵌入式 Key-Value 存储引擎，使用现代 C++ 构建。

针对传统 LSM-Tree 在大 Value 场景下写放大严重的痛点，本项目将真实 Value 顺序剥离至追加段文件（ValueLog），LSM-Tree 仅索引轻量级指针（`VLogPointer`），在保证强一致性与持久化（WAL + Manifest）的前提下大幅削减 I/O 放大，充分发挥 NVMe/SSD 的物理顺序写入带宽。

---

## 目录
- [架构全景](#架构全景-system-architecture)
- [核心技术特性](#核心技术特性-key-features)
- [关键工程挑战与优化](#关键工程挑战与优化-engineering-highlights)
- [性能基准测试](#性能基准测试-performance-benchmarks)
- [快速上手](#快速上手-quick-start)
- [代码目录结构](#代码目录结构-directory-layout)

---

## 架构全景 (System Architecture)

```text
                       [ Client Put / Delete / Get ]
                                     │
       ┌─────────────────────────────┴─────────────────────────────┐
       ▼                                                           ▼
┌───────────────────────────────┐               ┌───────────────────────────────────┐
│     Write Path (写入管道)     │               │        Read Path (点查管道)       │
├───────────────────────────────┤               ├───────────────────────────────────┤
│ 1. CAS Leader-Follower 组提交 │               │ 1. 查询 Active MemTable (跳表)     │
│ 2. VLog Sequential Append     │               │ 2. 逆序遍历 Immutable MemTable 队列│
│ 3. Batch WAL Log              │               │ 3. 查询 L0 ~ L6 SSTable (Bloom)   │
│ 4. SkipList MemTable Insert   │               │ 4. 获取 VLogPointer 并在 VLog 读真实值│
└──────────────┬────────────────┘               └───────────────────────────────────┘
               │
               ▼
┌───────────────────────────────────────────────────────────────────────────────────┐
│                           Background Priority Subsystems                          │
├─────────────────────────────────────────┬─────────────────────────────────────────┤
│ High-Priority Pool (1 Worker)           │ Low-Priority Pool (2 Workers)           │
│ • Zero-Blackhole L0 Flush 刷盘          │ • Size-Based Leveled Compaction (L0~L6) │
│ • WAL Safe Truncation                   │ • Adaptive Sampling Passive VLog GC     │
└─────────────────────────────────────────┴─────────────────────────────────────────┘



核心技术特性 (Key Features)WiscKey 键值分离存储分离机制：Key 与元数据指针 VLogPointer (FileID, Offset, Size) 驻留于 LSM-Tree，变长 Value 顺序追加写入 vlog_storage/vlog_*.log。超低写放大：大幅缩减 LSM-Tree Compaction 期间的数据搬迁量，消除 80% 以上的无意义写放大。Lock-Free Group Commit (无锁组提交)借鉴 RocksDB 思想，基于 CAS 链表实现 Leader-Follower 组提交机制。前台高并发请求入队后选举单 Leader，批量聚合 I/O 并一次性刷写 VLog、WAL 与 MemTable，规避多线程锁竞争与上下文切换风暴。多缓冲 Immutable 队列与零盲区 Flush弹性缓冲：支持多段 ImmContext (Arena + SkipList) 缓冲队列，将阻塞水位线放宽至 8 槽位，平滑吸收流量尖刺。零读黑洞 (Zero Read-Blackhole)：调整状态机时序，在后台构建好 SSTable 并成功挂载至 levels_[0] 后才从队列中弹出，保证数据在落盘期间读路径全程可见。线程池优先级隔离调度High-Priority Pool (1 Worker)：独占负责 MemTable 刷盘，保证 L0 SSTable 生成与 WAL 日志截断的单调性与安全性。Low-Priority Pool (2 Workers)：负责跨层 Compaction 与段文件垃圾回收（GC），杜绝长耗时 I/O 阻塞前台。自适应 Garbage-First VLog GC真实垃圾率门禁：内置 max_garbage_ratio <= 0.20 硬拦截线，在顺序写入（0 垃圾率）场景下保持 100% 静默，杜绝无效重写。锁外快照点查：GC 采样与全量清洗时采用快照读，避免在全局锁内调用穿透式磁盘 I/O。关键工程挑战与优化 (Engineering Highlights)痛点问题根因剖析终极解决方案读穿透黑洞(Read Blackhole)Flush 线程在 SSTable 刷盘前过早 pop_front()，导致该批数据在 200ms 刷盘期内脱离读路径。严格保持内存指针可见性，新 SSTable 注册入 Manifest 并挂载至 levels_[0] 后，再原子出队。锁内系统调用引起的延迟毛刺Compaction 大小校验时在全局写锁内循环调用 std::filesystem::file_size（频繁发起 stat() 内核系统调用）。读写解耦，仅持有微秒级锁拷贝 shared_ptr 快照，在锁外完成大小统计与分层判定。0 垃圾段误清洗导致写放大旧兜底机制在顺序写（0 垃圾）场景下误将文件标记为 100% 垃圾，凭空搬迁数 GB 数据引发 1.7s 卡顿。彻底拔除伪造垃圾率的强行兜底，设置 20% 垃圾率硬门禁与段积压门禁，顺序写 0 额外写放大。多线程 Flush 下的 WAL 数据抹除多线程并发刷盘时，先完成的线程调用 wal_.ResetLog() 误将后一个线程尚在内存的数据日志抹除。约束 High-Pri 线程池为单 Worker，保证 Flush 单调顺序性；仅在队列完全排空时安全截断 WAL。性能基准测试 (Performance Benchmarks)测试环境：WSL2 (Ubuntu 22.04 LTS), 8 Virtual Cores, NVMe SSD (ext4)。1. FILLSEQ（单线程 100 万条 4KB 顺序写入）Plaintext==================================================
  RocksDB-Style Benchmark Report: FILLSEQ
==================================================
 运行总耗时 (Time)    : 6.386 秒
 总吞吐量 (Ops)      : 1,000,000 笔操作
 平均速率 (QPS)      : 156,583 ops/sec
 数据带宽 (Bandwidth): 612.25 MB/sec
--------------------------------------------------
 延迟分布分析 (Latency Distribution):
   Average (平均)    : 5.6 微秒 (us)
   p50 (中位数)      : 3 微秒 (us)
   p90 (90分位)      : 4 微秒 (us)
   p99 (99分位)      : 21 微秒 (us)
   p99.9 (超细分位)  : 51 微秒 (us)
   Max (最大卡顿)    : 202 毫秒 (us)
==================================================
2. 1000 并发长稳压测（5000 万 Key / 175 GB 写入）Plaintext==================================================
  1000并发 5000万Key 4KB Value 长稳压测报告
==================================================
 运行总耗时 (Time)    : 930.017 秒 (~15.5 分钟)
 总吞吐量 (Ops)      : 43,956,325 笔操作
 平均速率 (QPS)      : 47,264 ops/sec
 数据带宽 (Bandwidth): 184.81 MB/sec (打满 TLC 颗粒原生写入速度)
--------------------------------------------------
 延迟分布分析:
   p50 (中位数)      : 3.14 毫秒 (us)
   p90 (90分位)      : 47.6 毫秒 (us)
   p99 (99分位)      : 169.0 毫秒 (us)
==================================================
快速上手 (Quick Start)1. 编译构建Bash# 克隆仓库
git clone [https://github.com/linlin0214/lsmtree-wisckey.git](https://github.com/linlin0214/lsmtree-wisckey.git)
cd lsmtree-wisckey

# 创建构建目录并编译
mkdir build && cd build
cmake ..
make -j$(nproc)
2. 运行基准压测Bash# 执行 RocksDB-Style 顺序写入压测
./db_bench --benchmarks=fillseq --num=1000000 --value_size=4096
3. 基础 API 示例C++#include "DB.h"
#include <iostream>

int main() {
    // 1. 初始化数据库实例
    DB db("./data_storage");

    // 2. 写入键值对 (Put)
    db.Put(1001, "Hello WiscKey LSM-Tree!");

    // 3. 读取键值对 (Get)
    std::string val = db.Get(1001);
    std::cout << "Key 1001: " << val << std::endl;

    // 4. 删除键值对 (Delete - 写入墓碑)
    db.Delete(1001);

    // 5. 再次查询验证
    std::string deleted_val = db.Get(1001);
    std::cout << "Key 1001 after delete: " << deleted_val << std::endl; // 输出 NOT_FOUND

    return 0;
}
代码目录结构 (Directory Layout)Plaintext├── Arena.h             # 内存池管理 (Bump Allocator)
├── skiplist.h          # 并发安全/轻量级内存跳表实现
├── ThreadWrite.h       # CAS 组提交状态机 (Leader-Follower Batching)
├── ValueLog.h          # WiscKey 分段文件管理 (Append/Read/GC)
├── WalManager.h        # 预写日志管理与崩溃恢复状态机
├── SSTableBuilder.h    # SSTable 序列化与 Index/Filter Block 构造器
├── SSTableReader.h     # SSTable 内存映射点查与 LRU Cache 桥接
├── Compactor.h         # Leveled Compaction 归并下沉算法实现
├── ManifestManager.h   # VersionEdit 元数据日志与版本应用
├── LRUCache.h          # 16 分片的高并发 LRU Block Cache
├── ThreadPool.h        # 基于优先级隔离的任务线程池
└── DB.h                # 顶层存储引擎统一入口类
