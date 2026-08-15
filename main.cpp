#include <chrono>
#include <iostream>
#include <mutex>
#include <sstream>
#include <atomic>
#include <thread>
#include "src/ThreadPool.h"

void safeprint(std::string_view msg){
    static std::mutex mutex_;
    std::unique_lock<std::mutex> lock_(mutex_);
    std::cout << msg << std::endl;
}

int main(){
    std::atomic<int> completed_tasks_{0};
    const int total_thread_ = 20;
    const int thread_count = 4;

    {
        ThreadPool pool(thread_count);
        for(int i=0;i<total_thread_;i++){
            pool.Enqueue([i,&completed_tasks_](){
                std::this_thread::sleep_for(std::chrono::milliseconds(20));

                std::stringstream ss;
                ss << i << ' ' << std::this_thread::get_id() << ' ';
                safeprint(ss.str());

                completed_tasks_.fetch_add(1);
            });
        }
        safeprint(">>> 前台 20 个任务已全部投递，离开作用域准备析构...");
    }
    return 0;

}