#pragma once

#include <algorithm>
#include <cstring>
#include <mutex>
#include <vector>

// 环形缓冲区：存放已经写入、还没被回调取走的音频。
// 容量比设备一次要的多一些，某次写入稍微晚到也不会断流。
namespace audioshare {

class Ring {
public:
    void reset(size_t capacityFrames, int bytesPerFrame) {
        std::lock_guard<std::mutex> lock(mutex_);
        bytesPerFrame_ = bytesPerFrame > 0 ? bytesPerFrame : 4;
        capacityFrames_ = capacityFrames;
        buffer_.assign(capacityFrames * (size_t) bytesPerFrame_, 0);
        head_ = 0;
        tail_ = 0;
        size_ = 0;
    }

    /**
     * 写入音频。
     *
     * 满了就丢最旧的：旧音频反正已经晚了，留着只会让它后面的也跟着晚。
     * 新数据永远全收，调用方不需要等待。
     */
    void write(const uint8_t* data, size_t frames) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (buffer_.empty() || frames == 0) return;
        if (frames > capacityFrames_) {
            // 要写的数据比整个缓冲区还大：只有最后一段还有用，开头的直接跳过，
            // 缓冲区里原有的也全部作废。
            const size_t skip = frames - capacityFrames_;
            data += skip * (size_t) bytesPerFrame_;
            frames = capacityFrames_;
            // 读写位置都要归零，否则从旧位置读起，顺序会乱。
            head_ = 0;
            tail_ = 0;
            size_ = 0;
        } else if (size_ + frames > capacityFrames_) {
            // 放不下了：丢掉最旧的部分，给新数据腾位置。
            const size_t drop = size_ + frames - capacityFrames_;
            head_ = (head_ + drop) % capacityFrames_;
            size_ -= drop;
        }
        // 写到数组末尾，不够的部分回绕到开头继续写。
        size_t take = frames;
        size_t first = std::min(take, capacityFrames_ - tail_);
        memcpy(buffer_.data() + tail_ * (size_t) bytesPerFrame_, data,
               first * (size_t) bytesPerFrame_);
        if (take > first) {
            memcpy(buffer_.data(), data + first * (size_t) bytesPerFrame_,
                   (take - first) * (size_t) bytesPerFrame_);
        }
        tail_ = (tail_ + take) % capacityFrames_;
        size_ += take;
    }

    /**
     * 取出音频，不够就取多少给多少。
     *
     * @param frames 想要多少帧
     * @param out 取出的数据放这里
     * @return 实际取出的帧数
     */
    size_t read(uint8_t* out, size_t frames) {
        std::lock_guard<std::mutex> lock(mutex_);
        size_t take = std::min(size_, frames);
        size_t first = std::min(take, capacityFrames_ - head_);
        memcpy(out, buffer_.data() + head_ * (size_t) bytesPerFrame_, first * (size_t) bytesPerFrame_);
        if (take > first) {
            memcpy(out + first * (size_t) bytesPerFrame_, buffer_.data(),
                   (take - first) * (size_t) bytesPerFrame_);
        }
        head_ = (head_ + take) % capacityFrames_;
        size_ -= take;
        return take;
    }

    /**
     * 调整容量。里面已有的音频尽量保留，容量变小时放不下的部分丢掉。
     */
    void setCapacity(size_t capacityFrames, int bytesPerFrame) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (capacityFrames == 0) return;
        bytesPerFrame_ = bytesPerFrame > 0 ? bytesPerFrame : 4;
        std::vector<uint8_t> fresh(capacityFrames * (size_t) bytesPerFrame_, 0);
        const size_t keep = std::min(size_, capacityFrames);
        // 读位置要折算到新容量以内，否则按旧位置拷贝会越界。
        const size_t head = head_ % capacityFrames;
        const size_t first = std::min(keep, capacityFrames - head);
        memcpy(fresh.data() + head * (size_t) bytesPerFrame_,
               buffer_.data() + head_ * (size_t) bytesPerFrame_,
               first * (size_t) bytesPerFrame_);
        if (keep > first) {
            memcpy(fresh.data(), buffer_.data(), (keep - first) * (size_t) bytesPerFrame_);
        }
        buffer_.swap(fresh);
        capacityFrames_ = capacityFrames;
        size_ = keep;
        head_ = head;
        tail_ = (head + keep) % capacityFrames;
    }

    /** 还能再写多少帧。 */
    size_t freeFrames() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (capacityFrames_ == 0) return 0;
        return capacityFrames_ - size_;
    }

    /** 当前存了多少帧。 */
    size_t occupancyFrames() {
        std::lock_guard<std::mutex> lock(mutex_);
        return size_;
    }

private:
    mutable std::mutex mutex_;
    std::vector<uint8_t> buffer_;
    size_t capacityFrames_ = 0;
    size_t head_ = 0;   // 读位置
    size_t tail_ = 0;   // 写位置
    size_t size_ = 0;
    int bytesPerFrame_ = 4;
};


}  // 命名空间 audioshare
