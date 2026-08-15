#include "DB.h"
#include <iostream>
#include <vector>
#include <string>
#include <chrono>
#include <thread>
#include <random>
#include <filesystem>
#include <iomanip>
#include <algorithm>
#include <atomic>

namespace fs = std::filesystem;

// --- 线程局部统计结构（RocksDB 风格：无锁，极速收集） ---
struct ThreadStats {
    double elapsed_sec = 0.0;
    size_t bytes = 0;
    size_t ops = 0;
    // 物理记录操作耗时，预分配内存防止 1000 线程并发扩容拖垮内存
    std::vector<uint32_t> latencies_us; 

    ThreadStats() {
        latencies_us.reserve(20000); 
    }

    void AddOp(uint64_t us, size_t op_bytes) {
        latencies_us.push_back(static_cast<uint32_t>(us));
        ops++;
        bytes += op_bytes;
    }
};

// --- 环境清理函数 ---
void Cleanup(const std::string& db_dir) {
    std::cout << "[System] 正在清理历史数据 (" << db_dir << ")..." << std::endl;
    try {
        if (!fs::exists(db_dir)) return;
        for (const auto& entry : fs::directory_iterator(db_dir)) {
            std::string filename = entry.path().filename().string();
            std::string ext = entry.path().extension().string();

            if (ext == ".sst" || ext == ".wal" || ext == ".log" || 
                filename == "CURRENT" || filename.find("MANIFEST") != std::string::npos) {
                fs::remove(entry.path());
            }
            else if (entry.is_directory() && 
                    (filename.find("vlog") != std::string::npos || filename.find("vLog") != std::string::npos)) {
                for (const auto& sub_entry : fs::directory_iterator(entry.path())) {
                    fs::remove(sub_entry.path());
                }
            }
        }
        std::cout << "[System] 历史环境清理干净。" << std::endl;
    } catch (const std::exception& e) {
        std::cerr << "[Error] 清理失败: " << e.what() << std::endl;
    }
}

// --- 零内存分配数据池（线程安全） ---
std::string FastRandomValue(std::mt19937& gen, int min_len, int max_len) {
    static const std::string buffer_pool = []() {
        const int pool_size = 4 * 1024 * 1024; // 4MB 随机池
        std::string s;
        s.reserve(pool_size);
        std::mt19937 init_gen(42);
        static const char alphanum[] = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
        for (int i = 0; i < pool_size; ++i) {
            s += alphanum[init_gen() % (sizeof(alphanum) - 1)];
        }
        return s;
    }();

    std::uniform_int_distribution<int> len_dist(min_len, max_len);
    int len = len_dist(gen);
    std::uniform_int_distribution<int> offset_dist(0, buffer_pool.size() - len - 1);
    int offset = offset_dist(gen);
    
    return buffer_pool.substr(offset, len);
}

// --- 归并 1000 线程指标并打印报告 ---
void PrintStats(const std::string& bench_name, const std::vector<ThreadStats>& all_stats) {
    size_t total_ops = 0;
    size_t total_bytes = 0;
    double max_elapsed = 0.0;
    std::vector<uint32_t> merged_latencies;

    for (const auto& s : all_stats) {
        total_ops += s.ops;
        total_bytes += s.bytes;
        max_elapsed = std::max(max_elapsed, s.elapsed_sec);
    }
    merged_latencies.reserve(total_ops);
    for (const auto& s : all_stats) {
        merged_latencies.insert(merged_latencies.end(), s.latencies_us.begin(), s.latencies_us.end());
    }

    if (total_ops == 0 || max_elapsed == 0.0) return;

    double qps = total_ops / max_elapsed;
    double mb_s = (total_bytes / (1024.0 * 1024.0)) / max_elapsed;

    std::sort(merged_latencies.begin(), merged_latencies.end());

    double sum = 0;
    for (auto l : merged_latencies) sum += l;
    double avg_us = sum / merged_latencies.size();

    auto get_percentile = [&](double p) -> uint32_t {
        if (merged_latencies.empty()) return 0;
        size_t idx = static_cast<size_t>((p / 100.0) * merged_latencies.size());
        if (idx >= merged_latencies.size()) idx = merged_latencies.size() - 1;
        return merged_latencies[idx];
    };

    std::cout << "\n==================================================" << std::endl;
    std::cout << "  RocksDB-Style Benchmark Report: " << bench_name << std::endl;
    std::cout << "==================================================" << std::endl;
    std::cout << " 运行总耗时 (Time)   : " << std::fixed << std::setprecision(3) << max_elapsed << " 秒" << std::endl;
    std::cout << " 总吞吐量 (Ops)     : " << total_ops << " 笔操作" << std::endl;
    std::cout << " 平均速率 (QPS)     : " << std::fixed << std::setprecision(0) << qps << " ops/sec" << std::endl;
    std::cout << " 数据带宽 (Bandwidth): " << std::fixed << std::setprecision(2) << mb_s << " MB/sec" << std::endl;
    std::cout << "--------------------------------------------------" << std::endl;
    std::cout << "  延迟分布分析 (Latency Distribution):" << std::endl;
    std::cout << "   Average (平均)   : " << std::fixed << std::setprecision(1) << avg_us << " 微秒 (us)" << std::endl;
    std::cout << "   Min (最小)       : " << merged_latencies.front() << " 微秒 (us)" << std::endl;
    std::cout << "   p50 (中位数)     : " << get_percentile(50) << " 微秒 (us)" << std::endl;
    std::cout << "   p90 (90分位)     : " << get_percentile(90) << " 微秒 (us)" << std::endl;
    std::cout << "   p95 (95分位)     : " << get_percentile(95) << " 微秒 (us)" << std::endl;
    std::cout << "   p99 (99分位)     : " << get_percentile(99) << " 微秒 (us)" << std::endl;
    std::cout << "   p99.9 (超细分位)  : " << get_percentile(99.9) << " 微秒 (us)" << std::endl;
    std::cout << "   p99.99 (崩溃边缘) : " << get_percentile(99.99) << " 微秒 (us)" << std::endl;
    std::cout << "   Max (最大卡顿)   : " << merged_latencies.back() << " 微秒 (us)" << std::endl;
    std::cout << "==================================================\n" << std::endl;
}

// --- 1. [fillseq] 顺序写入测试 ---
void RunFillSeq(const std::string& db_dir, int total_ops, size_t val_size) {
    Cleanup(db_dir);
    std::cout << "[Bench] 启动 fillseq 顺序物理注入..." << std::endl;

    DB db(db_dir);
    std::vector<ThreadStats> stats(1);
    
    std::mt19937 gen(42);
    auto start = std::chrono::high_resolution_clock::now();

    for (int i = 0; i < total_ops; ++i) {
        std::string val = FastRandomValue(gen, val_size, val_size);
        
        auto op_start = std::chrono::high_resolution_clock::now();
        db.Put(i, val);
        auto op_end = std::chrono::high_resolution_clock::now();
        
        auto us = std::chrono::duration_cast<std::chrono::microseconds>(op_end - op_start).count();
        stats[0].AddOp(us, sizeof(int) + val_size);
    }

    auto end = std::chrono::high_resolution_clock::now();
    stats[0].elapsed_sec = std::chrono::duration<double>(end - start).count();

    PrintStats("FILLSEQ (顺序写入测试)", stats);
}

// --- 2. [fillrandom] 随机写入测试 ---
void RunFillRandom(const std::string& db_dir, int total_ops, size_t val_size) {
    Cleanup(db_dir);
    std::cout << "[Bench] 启动 fillrandom 随机注入..." << std::endl;

    DB db(db_dir);
    std::vector<ThreadStats> stats(1);
    
    std::mt19937 gen(1337);
    std::uniform_int_distribution<int> key_dis(0, total_ops * 2);
    
    auto start = std::chrono::high_resolution_clock::now();

    for (int i = 0; i < total_ops; ++i) {
        int key = key_dis(gen);
        std::string val = FastRandomValue(gen, val_size, val_size);
        
        auto op_start = std::chrono::high_resolution_clock::now();
        db.Put(key, val);
        auto op_end = std::chrono::high_resolution_clock::now();
        
        auto us = std::chrono::duration_cast<std::chrono::microseconds>(op_end - op_start).count();
        stats[0].AddOp(us, sizeof(int) + val_size);
    }

    auto end = std::chrono::high_resolution_clock::now();
    stats[0].elapsed_sec = std::chrono::duration<double>(end - start).count();

    PrintStats("FILLRANDOM (随机写入测试)", stats);
}

// --- 3. [readrandom] 1000 线程并发只读点查测试 ---
void RunReadRandom(const std::string& db_dir, int max_key_range, int ops_per_thread, int thread_count) {
    std::cout << "[Bench] 启动 readrandom 千线程大键域只读测试 (拉起 " << thread_count << " 个并发读线程)..." << std::endl;

    DB db(db_dir);
    std::vector<ThreadStats> all_stats(thread_count);
    std::vector<std::thread> workers;
    workers.reserve(thread_count);

    auto start = std::chrono::high_resolution_clock::now();

    for (int t = 0; t < thread_count; ++t) {
        workers.emplace_back([&, t]() {
            std::random_device rd;
            std::mt19937 gen(rd() + t);
            std::uniform_int_distribution<int> key_dis(0, max_key_range);
            
            auto t_start = std::chrono::high_resolution_clock::now();
            for (int i = 0; i < ops_per_thread; ++i) {
                int key = key_dis(gen);
                
                auto op_start = std::chrono::high_resolution_clock::now();
                std::string val = db.Get(key);
                auto op_end = std::chrono::high_resolution_clock::now();
                
                auto us = std::chrono::duration_cast<std::chrono::microseconds>(op_end - op_start).count();
                size_t read_bytes = 16 + (val == "NOT_FOUND" ? 0 : val.size());
                all_stats[t].AddOp(us, read_bytes);
            }
            auto t_end = std::chrono::high_resolution_clock::now();
            all_stats[t].elapsed_sec = std::chrono::duration<double>(t_end - t_start).count();
        });
    }

    for (auto& t : workers) t.join();
    auto end = std::chrono::high_resolution_clock::now();
    
    double total_time = std::chrono::duration<double>(end - start).count();
    for (auto& s : all_stats) s.elapsed_sec = total_time;

    PrintStats("READRANDOM (1000 并发线程只读测试)", all_stats);
}

// --- 4. [readwhilewriting] 1000 线程大键域 (5000 万 Key / 4KB Value) 读写重压测试 ---
void RunReadWhileWriting(const std::string& db_dir, int total_ops, size_t val_size, int write_threads_count, int read_threads_count) {
    Cleanup(db_dir);
    std::cout << "[Bench] 启动 readwhilewriting 1000 线程 5000 万键域重压 (写线程: " 
              << write_threads_count << " | 读线程: " << read_threads_count 
              << " | 单条 Value: " << val_size << " 字节)..." << std::endl;

    DB db(db_dir);
    std::vector<ThreadStats> write_stats(write_threads_count);
    std::vector<ThreadStats> read_stats(read_threads_count);
    
    std::vector<std::thread> writers;
    std::vector<std::thread> readers;
    writers.reserve(write_threads_count);
    readers.reserve(read_threads_count);
    
    std::atomic<bool> write_phase_done{false};
    std::atomic<int> max_inserted_key{0};

    auto start = std::chrono::high_resolution_clock::now();

    for (int t = 0; t < write_threads_count; ++t) {
        writers.emplace_back([&, t]() {
            std::random_device rd;
            std::mt19937 gen(rd() + t);
            // 键域设为 50,000,000
            std::uniform_int_distribution<int> key_dis(0, 50000000);
            
            auto t_start = std::chrono::high_resolution_clock::now();
            int ops = total_ops / write_threads_count;
            for (int i = 0; i < ops; ++i) {
                int key = key_dis(gen);
                std::string val = FastRandomValue(gen, val_size, val_size);
                
                auto op_start = std::chrono::high_resolution_clock::now();
                db.Put(key, val);
                auto op_end = std::chrono::high_resolution_clock::now();
                
                auto us = std::chrono::duration_cast<std::chrono::microseconds>(op_end - op_start).count();
                write_stats[t].AddOp(us, sizeof(int) + val_size);
                
                if (key > max_inserted_key.load()) {
                    max_inserted_key.store(key);
                }
            }
            auto t_end = std::chrono::high_resolution_clock::now();
            write_stats[t].elapsed_sec = std::chrono::duration<double>(t_end - t_start).count();
        });
    }

    for (int t = 0; t < read_threads_count; ++t) {
        readers.emplace_back([&, t]() {
            std::random_device rd;
            std::mt19937 gen(rd() + t);
            
            auto t_start = std::chrono::high_resolution_clock::now();
            while (!write_phase_done.load()) {
                int range = max_inserted_key.load();
                if (range <= 0) {
                    std::this_thread::sleep_for(std::chrono::microseconds(500));
                    continue;
                }
                std::uniform_int_distribution<int> key_dis(0, range);
                int key = key_dis(gen);
                
                auto op_start = std::chrono::high_resolution_clock::now();
                std::string val = db.Get(key);
                auto op_end = std::chrono::high_resolution_clock::now();
                
                auto us = std::chrono::duration_cast<std::chrono::microseconds>(op_end - op_start).count();
                size_t read_bytes = 16 + (val == "NOT_FOUND" ? 0 : val.size());
                read_stats[t].AddOp(us, read_bytes);
            }
            auto t_end = std::chrono::high_resolution_clock::now();
            read_stats[t].elapsed_sec = std::chrono::duration<double>(t_end - t_start).count();
        });
    }

    for (auto& t : writers) t.join();
    write_phase_done.store(true);
    for (auto& t : readers) t.join();

    auto end = std::chrono::high_resolution_clock::now();
    double total_time = std::chrono::duration<double>(end - start).count();

    for (auto& s : write_stats) s.elapsed_sec = total_time;
    for (auto& s : read_stats) s.elapsed_sec = total_time;

    std::cout << "\n>>> 1000 线程混合读写压测完成，归并指标..." << std::endl;
    PrintStats("WRITE PATH (1000 线程 4KB 5000万Key 混合压测-写通道)", write_stats);
    PrintStats("READ PATH (1000 线程 4KB 5000万Key 混合压测-读通道)", read_stats);
}

// --- 5. 功能与正确性回归校验 ---
void RunReadCorrectnessTest(const std::string& db_dir) {
    Cleanup(db_dir); 
    std::cout << "\n[Test] 启动 WiscKey 读写与墓碑安全回归校验..." << std::endl;
    DB db(db_dir);

    int pass_count = 0;
    int total_cases = 0;

    auto assert_get = [&](int key, const std::string& expected, const std::string& case_name) {
        total_cases++;
        std::string actual = db.Get(key);
        if (actual == expected) {
            std::cout << "[PASS] " << case_name << std::endl;
            pass_count++;
        } else {
            std::cout << "[FAIL] " << case_name << "\n       期待值: " << expected << "\n       实际值: " << actual << std::endl;
        }
    };

    std::cout << "-> 阶段 1: 活跃内存跳表数据校验" << std::endl;
    db.Put(100, "Value_100_A");
    assert_get(100, "Value_100_A", "基础数据写入与读取");

    db.Put(100, "Value_100_B_Updated");
    assert_get(100, "Value_100_B_Updated", "覆盖写 (Update) 获取最新版本数据");

    std::cout << "-> 阶段 2: 墓碑 (Tombstone) 过滤链校验" << std::endl;
    db.Delete(100);
    assert_get(100, "NOT_FOUND", "物理删除后点查应拦截");
    assert_get(999, "NOT_FOUND", "查询从未写入的 Key");

    std::cout << "-> 阶段 3: WiscKey 大规模数据穿透落盘校验" << std::endl;
    
    std::mt19937 gen(42);
    for (int i = 1000; i < 20000; ++i) { 
        db.Put(i, FastRandomValue(gen, 100, 500));
    }

    db.Put(88888, "Deep_Target_Value_88888_In_VLog");

    for (int i = 20000; i < 50000; ++i) {
        db.Put(i, FastRandomValue(gen, 100, 500));
    }

    assert_get(88888, "Deep_Target_Value_88888_In_VLog", "穿透多层 SST 提取底层 vLog 真值");

    std::cout << "\n>>> 回归测试通过率: " << pass_count << " / " << total_cases << std::endl;
    if (pass_count == total_cases) {
        std::cout << " 恭喜！读写全路径物理闭环、逻辑完全正确！" << std::endl;
    } else {
        std::cout << " 警告：检测到不一致性，系统层存在逻辑 Bug。" << std::endl;
    }
}

// --- 6. 交互式点查探针 ---
void RunInteractiveSearch(const std::string& db_dir) {
    std::cout << "\n[Interactive] 正在从 " << db_dir << " 冷启动恢复..." << std::endl;
    
    auto start_load = std::chrono::high_resolution_clock::now();
    DB db(db_dir);
    auto end_load = std::chrono::high_resolution_clock::now();
    std::chrono::duration<double> load_diff = end_load - start_load;
    
    std::cout << ">>> 数据库加载完成！冷启动恢复耗时: " << load_diff.count() << " 秒" << std::endl;

    while (true) {
        std::cout << "\n===================================" << std::endl;
        std::cout << "请输入查询 Key (输入 -1 返回主菜单): ";
        int key;
        if (!(std::cin >> key)) {
            std::cin.clear();
            std::cin.ignore(10000, '\n');
            continue;
        }
        if (key == -1) break;

        auto start = std::chrono::high_resolution_clock::now();
        std::string value = db.Get(key);
        auto end = std::chrono::high_resolution_clock::now();
        std::chrono::duration<double, std::micro> elapsed = end - start;

        if (value == "NOT_FOUND") {
            std::cout << " 结果: NOT_FOUND | 耗时: " << elapsed.count() << " 微秒 (us)" << std::endl;
        } else {
            std::cout << " 结果: 成功 (大小: " << value.size() << " 字节) | 耗时: " << elapsed.count() << " 微秒 (us)" << std::endl;
            std::cout << "   内容预览: [" << value.substr(0, 50) << (value.size() > 50 ? "..." : "") << "]" << std::endl;
        }
    }
}

// --- 7. [longterm] 1000 线程 5000 万大 Key 域长稳态极限压测 ---
void RunLongTermBench(const std::string& db_dir, int duration_minutes, int write_threads_count, size_t val_size) {
    Cleanup(db_dir);
    std::cout << "\n==================================================" << std::endl;
    std::cout << " 启动 " << duration_minutes << " 分钟长稳态千线程 5000 万大 Key 域极限压测" << std::endl;
    std::cout << " 线程数: " << write_threads_count << " | 单条 Value 大小: " << val_size 
              << " 字节 | 随机 Key 空间: 50,000,000" << std::endl;
    std::cout << "==================================================\n" << std::endl;

    DB db(db_dir);
    std::atomic<bool> stop_flag{false};
    std::atomic<uint64_t> global_ops{0};
    std::atomic<uint64_t> global_bytes{0};
    
    std::vector<ThreadStats> all_stats(write_threads_count);
    std::vector<std::thread> workers;
    workers.reserve(write_threads_count);

    auto bench_start = std::chrono::high_resolution_clock::now();

    // A. 采样监控线程
    std::thread monitor_thread([&]() {
        uint64_t last_ops = 0;
        auto last_time = std::chrono::high_resolution_clock::now();

        while (!stop_flag.load()) {
            std::this_thread::sleep_for(std::chrono::seconds(30));
            if (stop_flag.load()) break;

            auto now = std::chrono::high_resolution_clock::now();
            double sample_sec = std::chrono::duration<double>(now - last_time).count();
            uint64_t current_ops = global_ops.load();
            
            uint64_t delta_ops = current_ops - last_ops;
            double instant_qps = delta_ops / sample_sec;

            uint64_t disk_usage_bytes = 0;
            try {
                for (const auto& p : fs::recursive_directory_iterator(db_dir)) {
                    if (p.is_regular_file()) disk_usage_bytes += p.file_size();
                }
            } catch (...) {}

            double disk_gb = disk_usage_bytes / (1024.0 * 1024.0 * 1024.0);
            double total_elapsed_min = std::chrono::duration<double>(now - bench_start).count() / 60.0;

            std::cout << "[Monitor] 已运行: " << std::fixed << std::setprecision(1) << total_elapsed_min << " min"
                      << " | 窗口 QPS: " << std::setprecision(0) << instant_qps << " ops/s"
                      << " | 累计 Ops: " << current_ops
                      << " | 磁盘占用: " << std::setprecision(2) << disk_gb << " GB" << std::endl;

            last_ops = current_ops;
            last_time = now;
        }
    });

    // B. 1000 个并发工作写线程
    for (int t = 0; t < write_threads_count; ++t) {
        workers.emplace_back([&, t]() {
            std::random_device rd;
            std::mt19937 gen(rd() + t);
            
            // 工业级大 Key 域：50,000,000
            std::uniform_int_distribution<int> key_dis(0, 50000000); 

            auto t_start = std::chrono::high_resolution_clock::now();

            while (!stop_flag.load()) {
                int key = key_dis(gen);
                std::string val = FastRandomValue(gen, val_size, val_size);

                auto op_start = std::chrono::high_resolution_clock::now();
                db.Put(key, val);
                auto op_end = std::chrono::high_resolution_clock::now();

                auto us = std::chrono::duration_cast<std::chrono::microseconds>(op_end - op_start).count();
                all_stats[t].AddOp(us, sizeof(int) + val_size);

                global_ops.fetch_add(1, std::memory_order_relaxed);
                global_bytes.fetch_add(sizeof(int) + val_size, std::memory_order_relaxed);
            }

            auto t_end = std::chrono::high_resolution_clock::now();
            all_stats[t].elapsed_sec = std::chrono::duration<double>(t_end - t_start).count();
        });
    }

    // C. 维持运行
    std::this_thread::sleep_for(std::chrono::minutes(duration_minutes));
    stop_flag.store(true);

    for (auto& t : workers) t.join();
    if (monitor_thread.joinable()) monitor_thread.join();

    auto bench_end = std::chrono::high_resolution_clock::now();
    double total_time = std::chrono::duration<double>(bench_end - bench_start).count();
    for (auto& s : all_stats) s.elapsed_sec = total_time;

    PrintStats("1000并发 5000万Key 4KB Value 长稳压测报告", all_stats);
}

// --- 主入口程序 ---
int main(int argc, char* argv[]) {
    (void)argc;
    #ifdef _WIN32
    system("chcp 65001 > nul");
    #endif

    fs::path exe_path = fs::absolute(argv[0]); 
    fs::path root_dir = exe_path.parent_path().parent_path();
    fs::path data_dir = root_dir / "data";

    std::string engine_dir = data_dir.string();

    std::cout << "[System] 引擎定位根目录: " << root_dir << std::endl;
    std::cout << "[System] 最终数据存放点: " << engine_dir << std::endl;

    try {
        if (!fs::exists(data_dir)) {
            fs::create_directories(data_dir);
        }
    } catch (const std::exception& e) {
        std::cerr << "[Error] 目录初始化失败: " << e.what() << std::endl;
    }
    
    int choice = 0;

    while (true) {
        std::cout << "\n======= LSM-Tree/WiscKey db_bench 性能评测系统 =======" << std::endl;
        std::cout << "1. [fillseq] 顺序物理注入 (1,000,000 次 / 4KB Value)" << std::endl;
        std::cout << "2. [fillrandom] 随机高压写入与 Compaction/GC 回收压力测试" << std::endl;
        std::cout << "3. [readrandom] 1000 线程并发只读点查测试 (1000 线程 / 5000万Key 域)" << std::endl;
        std::cout << "4. [readwhilewriting] 1000 线程并发读写交叉测试 (500写 / 500读 / 5000万Key)" << std::endl;
        std::cout << "5. 运行完整功能与正确性回归测试" << std::endl;
        std::cout << "6. 进入交互式热点探针模式 (不清理磁盘元数据)" << std::endl;
        std::cout << "7. [Endurance] 1000 线程长稳态极限压测 (1000 并发写线程 / 5000万Key / 4KB Value)" << std::endl;
        std::cout << "8. [Danger!] 强制清理磁盘数据目录" << std::endl;
        std::cout << "0. 退出" << std::endl;
        std::cout << "==========================================================" << std::endl;
        std::cout << "请输入选项: ";
        
        if (!(std::cin >> choice)) break;
        if (choice == 0) break;

        switch (choice) {
            case 1: RunFillSeq(engine_dir, 1000000, 4096); break;
            case 2: RunFillRandom(engine_dir, 1000000, 4096); break;
            case 3: RunReadRandom(engine_dir, 50000000, 1000, 1000); break;  // 1000 读线程，5000万 Key 范围
            case 4: RunReadWhileWriting(engine_dir, 1000000, 4096, 500, 500); break; // 1000 读写线程
            case 5: RunReadCorrectnessTest(engine_dir); break;
            case 6: RunInteractiveSearch(engine_dir); break;
            case 7: RunLongTermBench(engine_dir, 15, 1000, 4096); break; // 1000 线程，5000万 Key，4KB Value
            case 8: Cleanup(engine_dir); break;
            default: std::cout << "无效选项，请重新输入。" << std::endl;
        }

        std::cout << "\n[OK] 测试阶段运行完毕。" << std::endl;
    }

    return 0;
}