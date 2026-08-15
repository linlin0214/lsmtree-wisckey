#pragma once

#include <string>
#include <unordered_map>
#include <cstring>
#include <iostream>
#include <mutex>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>

class RaftLogEngine {
public:
    struct LogHeader {
        uint64_t index;
        uint64_t term;
        uint32_t val_size;
    };

    RaftLogEngine(const std::string& log_path) 
        : log_path_(log_path), active_fd_(-1), last_index_(0), first_index_(1) {
        
        // 🚀 使用 O_RDWR | O_CREAT 以读写且自动创建模式打开物理账本
        active_fd_ = ::open(log_path_.c_str(), O_RDWR | O_CREAT, 0644);
        if (active_fd_ < 0) {
            throw std::runtime_error("无法打开或创建 Raft 日志物理文件: " + log_path_);
        }

        // 🚀 核心看点：冷启动自愈物理扫描，重塑内存中的 O(1) 物理索引映射表
        RecoverIndex();
    }

    ~RaftLogEngine() {
        std::lock_guard<std::mutex> lock(mtx_);
        if (active_fd_ >= 0) {
            ::close(active_fd_);
        }
    }

    // 🚀 1. 顺序追加：利用标准追加物理 write，强制落盘
    void Append(uint64_t index, uint64_t term, const std::string& value) {
        std::lock_guard<std::mutex> lock(mtx_);
        
        LogHeader header{index, term, static_cast<uint32_t>(value.size())};
        
        // 获取当前的物理文件偏移量，作为当前 Index 的检索锚点
        off_t offset = ::lseek(active_fd_, 0, SEEK_END);

        // 写入 20 字节的固定长度包头
        if (::write(active_fd_, &header, sizeof(header)) != sizeof(header)) {
            throw std::runtime_error("RaftLog 包头写入失败！");
        }
        // 写入真正的 Payload 日志载荷
        if (!value.empty()) {
            if (::write(active_fd_, value.data(), value.size()) != static_cast<ssize_t>(value.size())) {
                throw std::runtime_error("RaftLog 载荷写入失败！");
            }
        }

        // 强一致性屏障：物理刷盘，确保即使系统瞬间断电，日志也已固化到 SSD 介质中
        ::fdatasync(active_fd_);

        // 登记 O(1) 物理坐标
        index_to_offset_[index] = offset;
        last_index_ = index;
    }

    // 🚀 2. 并发安全读取：使用 pread，不改动文件物理指针，天然支持多线程极速并发读取
    bool Get(uint64_t index, uint64_t& out_term, std::string& out_value) {
        std::lock_guard<std::mutex> lock(mtx_);
        
        auto it = index_to_offset_.find(index);
        if (it == index_to_offset_.end()) return false;

        off_t offset = it->second;
        LogHeader header;
        
        // 读出包头
        if (::pread(active_fd_, &header, sizeof(header), offset) != sizeof(header)) {
            return false;
        }

        out_term = header.term;
        out_value.resize(header.val_size);

        // 读出载荷
        if (header.val_size > 0) {
            if (::pread(active_fd_, out_value.data(), header.val_size, offset + sizeof(LogHeader)) != static_cast<ssize_t>(header.val_size)) {
                return false;
            }
        }
        return true;
    }

    // 🚀 3. 后缀物理裁剪（Raft 核心回滚机制）：一瞬间将物理文件截断，零空间碎片
    void TruncateSuffix(uint64_t target_index) {
        std::lock_guard<std::mutex> lock(mtx_);
        
        if (target_index >= last_index_) return;

        // 寻找 target_index + 1 的物理偏移位置，作为物理截断点
        auto it = index_to_offset_.find(target_index + 1);
        if (it != index_to_offset_.end()) {
            off_t truncate_offset = it->second;
            
            // 物理调用 OS 截断函数，瞬间回收被截断日志的物理空间
            if (::ftruncate(active_fd_, truncate_offset) != 0) {
                throw std::runtime_error("物理文件截断失败！");
            }
            // 重置物理文件尾端指针
            ::lseek(active_fd_, truncate_offset, SEEK_SET);
        }

        // 物理清理内存索引映射表中所有高于 target_index 的陈旧项
        for (uint64_t i = target_index + 1; i <= last_index_; ++i) {
            index_to_offset_.erase(i);
        }

        last_index_ = target_index;
    }

    // 🚀 4. 前缀逻辑裁剪：Raft 触发 Snapshot 后，逻辑释放旧日志索引
    void TruncatePrefix(uint64_t target_index) {
        std::lock_guard<std::mutex> lock(mtx_);
        if (target_index <= first_index_) return;

        for (uint64_t i = first_index_; i < target_index; ++i) {
            index_to_offset_.erase(i);
        }
        first_index_ = target_index;
    }

    uint64_t GetLastIndex() const { return last_index_; }
    uint64_t GetFirstIndex() const { return first_index_; }

private:
    // 🚀 冷启动自愈：依次扫描物理字节流，秒级恢复索引
    void RecoverIndex() {
        off_t file_size = ::lseek(active_fd_, 0, SEEK_END);
        if (file_size <= 0) return;

        ::lseek(active_fd_, 0, SEEK_SET);
        off_t offset = 0;
        LogHeader header;

        while (offset + static_cast<off_t>(sizeof(header)) <= file_size) {
            if (::pread(active_fd_, &header, sizeof(header), offset) != sizeof(header)) {
                break; // 读穿或损坏
            }

            // 检查包的物理边界，防止尾部残骸
            if (offset + static_cast<off_t>(sizeof(header)) + header.val_size > file_size) {
                std::cerr << "[RaftLog 自愈] 发现尾部物理损坏记录，强制截断恢复！" << std::endl;
                if (::ftruncate(active_fd_, offset) == 0) {
                    ::lseek(active_fd_, offset, SEEK_SET);
                }
                break;
            }

            // 登记坐标
            index_to_offset_[header.index] = offset;
            last_index_ = header.index;

            offset += sizeof(header) + header.val_size;
        }
    }

    std::string log_path_;
    int active_fd_;
    uint64_t last_index_;
    uint64_t first_index_;
    std::unordered_map<uint64_t, off_t> index_to_offset_;
    std::mutex mtx_;
};