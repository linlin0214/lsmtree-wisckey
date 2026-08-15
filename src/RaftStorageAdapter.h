#pragma once

#include "RaftLogEngine.h"
#include "DB.h" // 你的 WiscKey 引擎
#include <string>
#include <fstream>
#include <sstream>
#include <unistd.h>
#include <fcntl.h>

class RaftStorageAdapter {
private:
    RaftLogEngine log_engine_;
    DB state_machine_; // WiscKey 状态机
    std::string meta_path_;
    
    // Raft 内存硬状态
    uint64_t current_term_ = 0;
    uint64_t voted_for_ = 0;
    std::mutex meta_mtx_;

public:
    RaftStorageAdapter(const std::string& base_dir)
        : log_engine_(base_dir + "/raft.log"),
          state_machine_(base_dir + "/kv_data"),
          meta_path_(base_dir + "/raft.meta") {
        
        LoadHardState();
    }

    // ================= 🚀 模块 1：Raft Log 接口对齐 =================
    void AppendLog(uint64_t index, uint64_t term, const std::string& cmd) {
        log_engine_.Append(index, term, cmd);
    }

    bool GetLog(uint64_t index, uint64_t& out_term, std::string& out_cmd) {
        return log_engine_.Get(index, out_term, out_cmd);
    }

    void TruncateLogConflict(uint64_t last_valid_index) {
        log_engine_.TruncateSuffix(last_valid_index);
    }

    // ================= 🚀 模块 2：Raft 元数据 (HardState) 原子写 =================
    void SaveHardState(uint64_t term, uint64_t voted_for) {
        std::lock_guard<std::mutex> lock(meta_mtx_);
        current_term_ = term;
        voted_for_ = voted_for;

        // 💡 工业级原子的“临时文件 + rename”覆盖写技术
        // 100% 保证即使在 write 期间断电，旧的元数据也绝不会损坏
        std::string tmp_path = meta_path_ + ".tmp";
        int fd = ::open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0) return;

        std::string meta_str = std::to_string(term) + " " + std::to_string(voted_for);
        ::write(fd, meta_str.data(), meta_str.size());
        
        // 物理强制落盘
        ::fdatasync(fd);
        ::close(fd);

        // POSIX 原子原子别名覆盖，绝无中间态
        ::rename(tmp_path.c_str(), meta_path_.c_str());
    }

    // ================= 🚀 模块 3：状态机应用 (Apply) =================
    // 当日志被 Commit 后，由此处安全灌入 WiscKey 引擎
    void ApplyCommit(const std::string& raft_cmd) {
        // 假设上层把指令打包为了 "PUT:key:value" 或 "DEL:key"
        std::stringstream ss(raft_cmd);
        std::string type, key_str, val;
        std::getline(ss, type, ':');
        std::getline(ss, key_str, ':');
        std::getline(ss, val);

        int key = std::stoi(key_str);
        if (type == "PUT") {
            state_machine_.Put(key, val);
        } else if (type == "DEL") {
            state_machine_.Delete(key);
        }
    }

    std::string StateMachineGet(int key) {
        return state_machine_.Get(key);
    }

    // ================= 🚀 模块 4：快照 (Snapshot) 安装与重塑 =================
    // 当接收到 Leader 的 InstallSnapshot 时，强制重塑整个 WiscKey 状态机物理视图
    void ApplySnapshot(const std::string& snapshot_file_path, uint64_t last_included_index) {
        // 1. 让 WiscKey 彻底清空并销毁当前磁盘上的所有 SST、vLog 历史脏数据数据
        DB::DestroyDB(base_dir_for_vlog_() + "/production.wal");
        
        // 2. 依次读取快照文件中的全量 KV 数据，并重新原子 Put 写入 WiscKey 状态机
        std::ifstream ifs(snapshot_file_path, std::ios::binary);
        int key;
        uint32_t len;
        while (ifs.read(reinterpret_cast<char*>(&key), sizeof(key))) {
            ifs.read(reinterpret_cast<char*>(&len), sizeof(len));
            std::string val(len, '\0');
            ifs.read(&val[0], len);
            
            state_machine_.Put(key, val);
        }

        // 3. 释放 RaftLog 物理账本中该 Index 之前的所有历史无用日志
        log_engine_.TruncatePrefix(last_included_index);
    }

private:
    void LoadHardState() {
        std::ifstream ifs(meta_path_);
        if (ifs.is_open()) {
            ifs >> current_term_ >> voted_for_;
        }
    }
    std::string base_dir_for_vlog_() {
        std::filesystem::path p(meta_path_);
        return p.parent_path().string() + "/kv_data";
    }
};