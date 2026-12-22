// 手机端的低延迟输出，基于 AAudio。
//
// Java 侧把音频写进来，AAudio 需要下一段音频时通过回调来取。AAudio 是 Android
// 专为低延迟设计的输出接口，这里申请了低延迟模式并独占设备。
//
// 这个库不打进应用，而是在运行时从服务端包里解出来加载，所以手机上不需要安装任何应用。

#include <aaudio/AAudio.h>
#include <android/log.h>
#include <jni.h>

#include <algorithm>
#include <atomic>
#include <unistd.h>
#include <cstring>
#include <mutex>

#include "ring.h"

namespace {

using audioshare::Ring;

constexpr const char* kTag = "AudioShareAAudio";

struct Engine {
    Ring ring;
    int bytesPerFrame = 4;
    int fadeFrames = 144;
    // 欠载次数：回调来要音频时缓冲区里不够。音频线程写，Java 线程读。
    std::atomic<int64_t> underruns{0};
    // 回调被调用的次数。流启动后如果一直不回调，说明它根本没在出声。
    std::atomic<int64_t> callbacks{0};
    int64_t fadeInFrames = 0;
    bool fastPath = false;
    int burstFrames = 0;
    int bufferFrames = 0;
    int channels = 2;
};

Engine g_engine;
// 流的指针。关闭流的线程和写入线程不是同一个，所以用原子指针。
std::atomic<AAudioStream*> g_stream{nullptr};
// 持有这把锁期间，流不会被关闭。
std::mutex g_streamMutex;

// 把一帧的每个声道都乘以增益，用于淡入淡出。
void scaleFrame(uint8_t* frame, float gain, int channels) {
    for (int c = 0; c < channels; c++) {
        uint8_t* sample = frame + c * 2;
        int16_t value = (int16_t) ((uint16_t) sample[0] | ((uint16_t) sample[1] << 8));
        int32_t scaled = (int32_t) (value * gain);
        if (scaled > 32767) scaled = 32767;
        if (scaled < -32768) scaled = -32768;
        sample[0] = (uint8_t) (scaled & 0xFF);
        sample[1] = (uint8_t) ((scaled >> 8) & 0xFF);
    }
}

aaudio_data_callback_result_t OnAudioReady(AAudioStream* stream, void* userData,
                                            void* audioData, int32_t numFrames) {
    Engine* engine = static_cast<Engine*>(userData);
    (void) stream;
    uint8_t* out = static_cast<uint8_t*>(audioData);
    const size_t wanted = (size_t) numFrames;
    const size_t bytes = wanted * (size_t) engine->bytesPerFrame;

    const size_t got = engine->ring.read(out, wanted);
    // 前几次回调各打一条日志。如果一条都没有，说明回调根本没被调用。
    const int64_t seen = engine->callbacks.fetch_add(1, std::memory_order_relaxed);
    if (seen < 3) {
        __android_log_print(ANDROID_LOG_INFO, kTag,
                            "callback %lld frames=%d got=%zu occupancy=%zu",
                            (long long) seen, (int) numFrames, got,
                            engine->ring.occupancyFrames());
    }

    if (got < wanted) {
        // 欠载了：把已有音频的尾部淡出，不然突然变成静音会爆音。
        if (got > 0) {
            const size_t fade = std::min((size_t) engine->fadeFrames, got);
            for (size_t i = 0; i < fade; i++) {
                const size_t frame = got - fade + i;
                scaleFrame(out + frame * (size_t) engine->bytesPerFrame,
                           (float) (fade - 1 - i) / (float) std::max<size_t>(1, fade - 1),
                           engine->channels);
            }
        }
        // 剩下的部分填静音。
        memset(out + got * (size_t) engine->bytesPerFrame, 0,
               bytes - got * (size_t) engine->bytesPerFrame);
        engine->fadeInFrames = engine->fadeFrames;
        engine->underruns.fetch_add(1, std::memory_order_relaxed);
    } else if (engine->fadeInFrames > 0) {
        // 音频又回来了：从静音突然变成有声同样会爆音，所以从头淡入。
        // 淡入可能要跨几次回调，用 fadeInFrames 记住进度。
        const int64_t done = engine->fadeFrames - engine->fadeInFrames;
        const size_t fade = std::min((size_t) engine->fadeInFrames, wanted);
        for (size_t i = 0; i < fade; i++) {
            scaleFrame(out + i * (size_t) engine->bytesPerFrame,
                       (float) (done + (int64_t) i)
                           / (float) std::max<int64_t>(1, engine->fadeFrames - 1),
                       engine->channels);
        }
        engine->fadeInFrames -= (int64_t) fade;
    }
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

}  // 命名空间

extern "C" {

JNIEXPORT jboolean JNICALL
Java_com_ysbing_audioshare_AudioOutput_nativeOpen(JNIEnv* env, jclass clazz,
                                                    jint sampleRate, jint channels) {
    if (g_stream.load(std::memory_order_acquire) != nullptr) return JNI_TRUE;

    AAudioStreamBuilder* builder = nullptr;
    aaudio_result_t result = AAudio_createStreamBuilder(&builder);
    if (result != AAUDIO_OK) return JNI_FALSE;

    g_engine.channels = channels;
    g_engine.bytesPerFrame = channels * 2;
    g_engine.underruns.store(0, std::memory_order_relaxed);
    g_engine.callbacks.store(0, std::memory_order_relaxed);
    g_engine.fadeInFrames = 0;

    AAudioStreamBuilder_setDirection(builder, AAUDIO_DIRECTION_OUTPUT);
    AAudioStreamBuilder_setPerformanceMode(builder, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    AAudioStreamBuilder_setSharingMode(builder, AAUDIO_SHARING_MODE_EXCLUSIVE);
    AAudioStreamBuilder_setFormat(builder, AAUDIO_FORMAT_PCM_I16);
    AAudioStreamBuilder_setChannelCount(builder, channels);
    AAudioStreamBuilder_setSampleRate(builder, sampleRate);
    AAudioStreamBuilder_setDataCallback(builder, &OnAudioReady, &g_engine);

    AAudioStream* stream = nullptr;
    result = AAudioStreamBuilder_openStream(builder, &stream);
    AAudioStreamBuilder_delete(builder);
    if (result != AAUDIO_OK || stream == nullptr) {
        __android_log_print(ANDROID_LOG_ERROR, kTag, "open failed %d", (int) result);
        if (stream != nullptr) AAudioStream_close(stream);
        return JNI_FALSE;
    }
    g_engine.bytesPerFrame = channels * 2;
    // 回调一次要多少帧（一次“突发”），以回调实际要的为准，取不到才用硬件的
    // 突发大小。环形缓冲区至少要装得下这么多。
    g_engine.burstFrames = AAudioStream_getFramesPerDataCallback(stream);
    if (g_engine.burstFrames <= 0) {
        g_engine.burstFrames = AAudioStream_getFramesPerBurst(stream);
    }
    g_engine.bufferFrames = AAudioStream_getBufferSizeInFrames(stream);
    // 只有独占设备的流才真正走低延迟通道。设备被共享时，系统混音器会接管，
    // 缓冲区大出好几倍，延迟反而不如普通的 AudioTrack。
    g_engine.fastPath =
            AAudioStream_getSharingMode(stream) == AAUDIO_SHARING_MODE_EXCLUSIVE;

    // 环形缓冲区先按设备缓冲区的 4 倍建一个，Java 侧知道突发大小后会再调
    // setCapacity 改成实际需要的大小。
    const int64_t frames = g_engine.bufferFrames > 0 ? g_engine.bufferFrames : 480;
    g_engine.ring.reset((size_t) (frames * 4), g_engine.bytesPerFrame);

    // 最后才把流存进全局指针：别的线程看到它时，引擎一定已经初始化完了。
    g_stream.store(stream, std::memory_order_release);

    __android_log_print(ANDROID_LOG_INFO, kTag,
                        "opened: burst=%d buffer=%d sharing=%d fast=%d",
                        g_engine.burstFrames, g_engine.bufferFrames,
                        (int) AAudioStream_getSharingMode(stream),
                        (int) g_engine.fastPath);
    return JNI_TRUE;
}

JNIEXPORT jboolean JNICALL
Java_com_ysbing_audioshare_AudioOutput_nativeStart(JNIEnv* env, jclass clazz) {
    // 加锁，防止启动的同时流被另一个线程关掉。
    std::lock_guard<std::mutex> lock(g_streamMutex);
    AAudioStream* stream = g_stream.load(std::memory_order_acquire);
    if (stream == nullptr) return JNI_FALSE;
    aaudio_result_t result = AAudioStream_requestStart(stream);
    if (result != AAUDIO_OK) {
        __android_log_print(ANDROID_LOG_ERROR, kTag, "start failed %d", (int) result);
        return JNI_FALSE;
    }
    return JNI_TRUE;
}

JNIEXPORT jboolean JNICALL
Java_com_ysbing_audioshare_AudioOutput_nativeIsRunning(JNIEnv* env, jclass clazz) {
    std::lock_guard<std::mutex> lock(g_streamMutex);
    AAudioStream* stream = g_stream.load(std::memory_order_acquire);
    if (stream == nullptr) return JNI_FALSE;
    // 启动是异步的，流要等第一次回调之后才变成已启动状态。这里最多等 100 毫秒，
    // 免得刚启动就判定失败，白白放弃低延迟通道。
    for (int i = 0; i < 40; i++) {
        if (AAudioStream_getState(stream) == AAUDIO_STREAM_STATE_STARTED) {
            return JNI_TRUE;
        }
        usleep(2500);
    }
    return AAudioStream_getState(stream) == AAUDIO_STREAM_STATE_STARTED
            ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jint JNICALL
Java_com_ysbing_audioshare_AudioOutput_nativeWrite(JNIEnv* env, jclass clazz,
                                                     jbyteArray array, jint offset,
                                                     jint length) {
    // 加锁，防止写入期间流被关闭，否则会写到已经释放的内存。
    std::lock_guard<std::mutex> lock(g_streamMutex);
    AAudioStream* stream = g_stream.load(std::memory_order_acquire);
    if (stream == nullptr) return -1;
    // 流丢了设备（蓝牙断开、输出被别的应用抢走）之后不会再播。返回 -1 让
    // 写入线程知道，不要再往环形缓冲区里塞数据。
    const aaudio_stream_state_t state = AAudioStream_getState(stream);
    if (state != AAUDIO_STREAM_STATE_STARTED
            && state != AAUDIO_STREAM_STATE_STARTING) {
        return -1;
    }
    const jsize arrayLength = env->GetArrayLength(array);
    if (offset < 0 || length < 0 || offset > arrayLength
            || length > arrayLength - offset) {
        return -1;
    }
    jbyte* data = env->GetByteArrayElements(array, nullptr);
    if (data == nullptr) return -1;
    const size_t bytes = (size_t) length;
    const size_t frames = bytes / (size_t) g_engine.bytesPerFrame;
    // 环形缓冲区总是全收，满了就丢最旧的，所以这里不会阻塞，音频也不会多排队。
    g_engine.ring.write((const uint8_t*) (data + offset), frames);
    env->ReleaseByteArrayElements(array, data, JNI_ABORT);
    return (jint) bytes;
}

JNIEXPORT void JNICALL
Java_com_ysbing_audioshare_AudioOutput_nativeSetRingCapacity(JNIEnv* env, jclass clazz,
                                                               jint frames) {
    if (frames <= 0) return;
    g_engine.ring.setCapacity((size_t) frames, g_engine.bytesPerFrame);
}

JNIEXPORT jint JNICALL
Java_com_ysbing_audioshare_AudioOutput_nativeOccupancy(JNIEnv* env, jclass clazz) {
    // 还没播出去的音频 = 环形缓冲区里等回调的 + 设备缓冲区里排队的。
    //
    // 设备缓冲区里有多少从外面看不到，只能估：回调每次取走一个突发，这部分
    // 马上就会播；其余的都还在排队。不加上这部分，Java 侧会以为输出已经空了，
    // 其实设备里还排着很多，于是继续写、越积越多。
    const int deviceFrames = g_engine.bufferFrames > g_engine.burstFrames
            ? g_engine.bufferFrames - g_engine.burstFrames : 0;
    return (jint) (g_engine.ring.occupancyFrames() + deviceFrames);
}

JNIEXPORT jint JNICALL
Java_com_ysbing_audioshare_AudioOutput_nativeFreeFrames(JNIEnv* env, jclass clazz) {
    return (jint) g_engine.ring.freeFrames();
}

JNIEXPORT jint JNICALL
Java_com_ysbing_audioshare_AudioOutput_nativeUnderruns(JNIEnv* env, jclass clazz) {
    return (jint) g_engine.underruns.load(std::memory_order_relaxed);
}

JNIEXPORT jboolean JNICALL
Java_com_ysbing_audioshare_AudioOutput_nativeIsFastPath(JNIEnv* env, jclass clazz) {
    return g_engine.fastPath ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jint JNICALL
Java_com_ysbing_audioshare_AudioOutput_nativeBurstFrames(JNIEnv* env, jclass clazz) {
    return g_engine.burstFrames;
}

JNIEXPORT jint JNICALL
Java_com_ysbing_audioshare_AudioOutput_nativeBufferFrames(JNIEnv* env, jclass clazz) {
    return g_engine.bufferFrames;
}

JNIEXPORT jboolean JNICALL
Java_com_ysbing_audioshare_AudioOutput_nativeIsPlaying(JNIEnv* env, jclass clazz) {
    std::lock_guard<std::mutex> lock(g_streamMutex);
    AAudioStream* stream = g_stream.load(std::memory_order_acquire);
    if (stream == nullptr) return JNI_FALSE;
    // 有些设备会接受启动却从不回调（流被接到了没人用的设备上）。最多等 200
    // 毫秒，看回调次数有没有增加。
    const int64_t first = g_engine.callbacks.load(std::memory_order_relaxed);
    for (int i = 0; i < 20; i++) {
        if (g_engine.callbacks.load(std::memory_order_relaxed) > first) {
            return JNI_TRUE;
        }
        usleep(10000);
    }
    return JNI_FALSE;
}

JNIEXPORT void JNICALL
Java_com_ysbing_audioshare_AudioOutput_nativeStop(JNIEnv* env, jclass clazz) {
    // 加锁，保证关闭时没有别的线程正在用这个流。
    std::lock_guard<std::mutex> lock(g_streamMutex);
    AAudioStream* stream = g_stream.exchange(nullptr, std::memory_order_acq_rel);
    if (stream == nullptr) return;
    AAudioStream_requestStop(stream);
    AAudioStream_close(stream);
}

}  // extern "C"
