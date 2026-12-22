// macOS system audio capture via ScreenCaptureKit (macOS 13+).
// Exports the same C interface as audio_capture.dll on Windows so the
// Dart layer can use identical FFI bindings on both platforms.
//
// Flow mirrors the Windows WASAPI implementation:
//   Initialize → Listen (TCP server) → Start (begin audio stream) → Stop/Cleanup

#import <Foundation/Foundation.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#import <CoreGraphics/CoreGraphics.h>
#include <AudioToolbox/AudioToolbox.h>
#include <sys/socket.h>
#include <netinet/tcp.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <pthread.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include <time.h>
#include <atomic>
#include <mutex>
#include <utility>

#include "audio_queue.h"
#include "stream_protocol.h"

// ---- Callback type (matches Windows declaration) ----
typedef void (*ConnectCallback)(const char* connectCode);

// ---- Global state ----
static volatile int g_bListening   = 0;
static volatile int g_bRunning     = 0;
static volatile int g_bConnected   = 0;
static char         g_connectCodeBuf[256] = {0};
static ConnectCallback g_connectCallback  = NULL;

// The descriptors are read and written from several threads, so they are
// atomic. A plain int would let a thread read a half written value, and it
// would let the close and the accept overwrite each other.
static std::atomic<int> g_listenFd(-1);
static std::atomic<int> g_clientFd(-1);
// The lock that keeps the socket of the phone alive while it is used.
static std::mutex g_clientFdMutex;

static pthread_t     g_listenThread;
static pthread_cond_t  g_listenReadyCond  = PTHREAD_COND_INITIALIZER;
static pthread_mutex_t g_listenReadyMutex = PTHREAD_MUTEX_INITIALIZER;
static int g_listenReady = 0;  // 0=pending, 1=ok, -1=error

// Objective-C objects — retained via __strong in a wrapper to avoid ARC issues
// in a mixed C/ObjC++ translation unit.
static __strong id g_stream   = nil;
static __strong id g_delegate = nil;

// True when the start gave up before the stream was running.
static std::atomic<bool> g_startTimedOut(false);

static pthread_mutex_t g_errorMutex = PTHREAD_MUTEX_INITIALIZER;
static int  g_lastErrorCode = 0;
static char g_lastErrorMessage[1024] = {0};
static thread_local char g_errorMessageSnapshot[1024] = {0};

// Keep only a short amount of PCM queued when the Android side falls behind.
// 4 KiB is about 21 ms at 48 kHz stereo PCM16. Every millisecond in the
// buffer is heard late, so the buffer is kept as small as a burst needs.
static const int kSocketAudioBufferBytes = 4 * 1024;

// The moment the last acknowledgement arrived.
static std::atomic<uint64_t> g_lastAckAtUs(0);
// The frames the phone has received and the frames that wait in its jitter
// buffer, in a single number. The two belong to the same acknowledgement,
// and two numbers read separately could come from two different
// acknowledgements.
static std::atomic<uint64_t> g_lastAck(0);

// The stream position of the next frame that is captured.
static uint64_t g_nextSeq = 0;

// ---- The queue between the capture and the sender ----
// The code is shared with Windows, see audio_queue.h.
//
// The capture never waits for the phone: it puts the audio into the queue
// and goes on. The sender takes it out when the phone has room for it. The
// audio that waits in the queue is heard late, so the queue drops what is
// too old instead of sending it late.
// The queue needs the clock and the margin, and both are defined further
// down, so the function that reads the answer is declared here and defined
// with the rest of the sender.
static void QueueCredit(void* user, audio_queue::Credit* credit);

static audio_queue::PacketQueue g_packetQueue(&QueueCredit, NULL);
static pthread_t g_senderThread = 0;



static uint64_t MonotonicMicros() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}

// ---- Helpers ----
// The slack between the margin and the age limit of the queue. The age
// limit has to be longer than the margin: the sender waits at most a
// margin's worth of time for the phone, and the audio that waits for the
// window has not become old.
static const uint32_t kQueueAgeSlackMs = 10;

// How old the audio in the queue may be before it is dropped.
//
// The age is only a little longer than the margin. The queue is what keeps
// the stream smooth, but the audio that waits there is heard late, and it
// waits there for good. The limit therefore follows the margin: the margin
// plus a slack of 10 ms for the answer that is still on its way.
static uint64_t QueueMaxAgeUs() {
    const uint32_t frames = stream_protocol::kCreditMarginFrames + kQueueAgeSlackMs * 48;
    return (uint64_t) frames * 1000000ULL / 48000ULL;
}

static void ClearCaptureError() {
    pthread_mutex_lock(&g_errorMutex);
    g_lastErrorCode = 0;
    g_lastErrorMessage[0] = '\0';
    pthread_mutex_unlock(&g_errorMutex);
}

static void SetCaptureError(int code) {
    pthread_mutex_lock(&g_errorMutex);
    g_lastErrorCode = code;
    g_lastErrorMessage[0] = '\0';
    pthread_mutex_unlock(&g_errorMutex);
}

static void SetNSErrorCaptureError(int code, NSError* error) {
    // The Flutter layer maps stable error codes to localized user-facing text.
    (void)error;
    SetCaptureError(code);
}

static bool IsScreenCapturePermissionError(NSError* error) {
    return error && [error.domain isEqualToString:SCStreamErrorDomain] &&
        error.code == SCStreamErrorUserDeclined;
}

static bool SendAll(int fd, const void* data, size_t len) {
    const uint8_t* ptr = (const uint8_t*)data;
    while (len > 0) {
        ssize_t sent = send(fd, ptr, len, 0);
        if (sent <= 0) return false;
        ptr += sent;
        len -= (size_t)sent;
    }
    return true;
}

// ---- TCP listen thread ----
// Accepts one Android client, reads the connectCode, fires callback.
// Mirrors Windows ListenThread().
static void* ListenThread(void* arg) {
    int port = (int)(intptr_t)arg;

    int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd < 0) {
        SetCaptureError(1101);
        goto fail;
    }
    g_listenFd = fd;

    {
        int opt = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

        struct sockaddr_in addr = {};
        addr.sin_family      = AF_INET;
        addr.sin_port        = htons((uint16_t)port);
        addr.sin_addr.s_addr = htonl(INADDR_ANY);

        if (bind(fd, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
            SetCaptureError(1102);
            goto fail;
        }
        if (listen(fd, 1) < 0) {
            SetCaptureError(1103);
            goto fail;
        }
    }

    g_bListening = 1;
    pthread_mutex_lock(&g_listenReadyMutex);
    g_listenReady = 1;
    pthread_cond_signal(&g_listenReadyCond);
    pthread_mutex_unlock(&g_listenReadyMutex);

    {
        struct sockaddr_in clientAddr = {};
        socklen_t addrLen = sizeof(clientAddr);
        int cfd = accept(fd, (struct sockaddr*)&clientAddr, &addrLen);
        if (cfd < 0) {
            if (g_bListening) {
                SetCaptureError(1106);
            }
            return NULL;
        }
        g_clientFd = cfd;

        int sndbuf = kSocketAudioBufferBytes;
        setsockopt(cfd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
        int noDelay = 1;
        setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &noDelay, sizeof(noDelay));
        // A phone that stops reading must not block the capture for ever.
        struct timeval sendTimeout;
        sendTimeout.tv_sec = 1;
        sendTimeout.tv_usec = 0;
        setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &sendTimeout, sizeof(sendTimeout));

        // The connect code comes first, terminated by a newline. Everything
        // after it are the acknowledgements of the phone.
        char buf[512] = {};
        uint8_t acc[512];
        size_t accLen = 0;
        size_t codeLen = 0;
        size_t total = 0;
        bool codeDone = false;
        while (!codeDone) {
            ssize_t n = recv(cfd, buf + total, sizeof(buf) - 1 - total, 0);
            if (n <= 0) break;
            total += (size_t)n;
            buf[total] = '\0';
            char* newline = strchr(buf, '\n');
            if (newline) {
                *newline = '\0';
                codeDone = true;
                codeLen = (size_t)(newline - buf);
                size_t leftover = total - codeLen - 1;
                if (leftover > 0 && leftover <= sizeof(acc)) {
                    memcpy(acc, newline + 1, leftover);
                    accLen = leftover;
                }
                break;
            }
            if (total >= sizeof(buf) - 1) {
                codeDone = true;
                codeLen = total;
                break;
            }
        }
        if (codeLen > 0) {
            // The code is copied into a fixed buffer. A longer one is cut
            // off, so a peer cannot write past the end of it.
            if (codeLen > sizeof(g_connectCodeBuf) - 1) {
                codeLen = sizeof(g_connectCodeBuf) - 1;
            }
            memcpy(g_connectCodeBuf, buf, codeLen);
            g_connectCodeBuf[codeLen] = '\0';
            g_bConnected = 1;
            if (g_connectCallback) g_connectCallback(g_connectCodeBuf);
        } else if (g_bListening) {
            SetCaptureError(1107);
        }

        // Read the acknowledgements. They say how much audio the phone has
        // received and how much waits in its jitter buffer, and the sender
        // waits for them, so the audio on its way stays bounded.
        while (g_bListening) {
            ssize_t n = recv(cfd, acc + accLen, sizeof(acc) - accLen, 0);
            if (n <= 0) break;
            accLen += (size_t)n;
            size_t off = 0;
            while (accLen - off >= (size_t)stream_protocol::kAckBytes) {
                if (stream_protocol::getU32(acc + off) == stream_protocol::kAckMagic) {
                    const uint32_t received = stream_protocol::getU32(acc + off + 4);
                    const uint32_t jitter = stream_protocol::getU32(acc + off + 8);
                    const uint64_t nowUs = MonotonicMicros();
                    // The time is written before the number. The number is
                    // the point where the sender synchronises, so the sender
                    // then sees the time of the same acknowledgement and not
                    // the time of the one before.
                    g_lastAckAtUs.store(nowUs);
                    g_lastAck.store(
                        ((uint64_t) jitter << 32) | (received & 0xFFFFFFFFULL),
                        std::memory_order_release);
                    // The sender waits for the credit. Waking it here saves
                    // the time it would spend polling for the answer.
                    g_packetQueue.notifyCredit();
                    off += (size_t)stream_protocol::kAckBytes;
                } else {
                    off += 1;
                }
            }
            accLen -= off;
            if (accLen > 0) memmove(acc, acc + off, accLen);
        }
    }
    return NULL;

fail:
    if (g_listenFd >= 0) { close(g_listenFd); g_listenFd = -1; }
    pthread_mutex_lock(&g_listenReadyMutex);
    g_listenReady = -1;
    pthread_cond_signal(&g_listenReadyCond);
    pthread_mutex_unlock(&g_listenReadyMutex);
    return NULL;
}

// Reads what the phone told the computer the last time it acknowledged. The
// sender waits for the phone, and the phone answers while it waits, so the
// answer is read again on every turn. A number that was read once would stop
// the stream for good.
static void QueueCredit(void* user, audio_queue::Credit* credit) {
    (void) user;
    const uint64_t ack = g_lastAck.load(std::memory_order_acquire);
    credit->receivedFrames = ack & 0xFFFFFFFFULL;
    credit->jitter = ack >> 32;
    credit->ackAtUs = g_lastAckAtUs.load();
    credit->nowUs = MonotonicMicros();
    credit->marginFrames = stream_protocol::kCreditMarginFrames;
    credit->queueMaxAgeUs = QueueMaxAgeUs();
}

// Forgets what the phone said. The queue counts the frames it sent from
// zero again, and the two counts have to start at the same place.
static void ClearCredit() {
    g_lastAck.store(0, std::memory_order_release);
    g_lastAckAtUs.store(0);
}

// ---- Sender thread: writes the frames to the socket ----
// The capture puts the audio into the queue, this thread takes it out and
// sends it. How much may be on its way is the phone's decision: it says how
// much it holds, and this thread waits when the phone has enough audio.
static void* SenderThread(void* arg) {
    (void) arg;
    // The phone has to be there before the first byte goes out: the format
    // header comes first, and without it the phone does not open its output.
    int cfd = -1;
    for (int i = 0; i < 600; i++) {
        cfd = g_clientFd.load(std::memory_order_acquire);
        // The wait also ends when the playback was stopped: this thread is
        // joined by the thread of the interface, and a phone that never
        // connects must not hold it for six seconds.
        if (cfd >= 0 || !g_bListening) break;
        usleep(10000);
    }
    if (cfd < 0) return NULL;

    // The format header tells the phone how to open the output. It comes
    // before the first frame.
    {
        std::lock_guard<std::mutex> fdLock(g_clientFdMutex);
        cfd = g_clientFd.load(std::memory_order_acquire);
        if (cfd < 0) return NULL;
        uint8_t header[stream_protocol::kFormatHeaderBytes];
        stream_protocol::writeFormatHeader(header, 48000, 2, 16,
                                           2 * (int)sizeof(short));
        if (!SendAll(cfd, header, sizeof(header))) {
            g_bRunning = 0;
            return NULL;
        }
    }

    for (;;) {
        audio_queue::Packet packet;
        if (!g_packetQueue.pop(packet)) break;

        {
            // The lock keeps the socket alive while it is used. The thread
            // that ends the playback closes it, and a closed number can be
            // given to another socket in the meantime.
            std::lock_guard<std::mutex> fdLock(g_clientFdMutex);
            const int cfd = g_clientFd;
            if (cfd < 0) break;
            uint8_t frameHeader[stream_protocol::kFrameHeaderBytes];
            stream_protocol::writeFrameHeader(frameHeader, packet.seq,
                                              packet.frameCount);
            // When the phone is gone, the stream stops instead of spinning
            // on a broken socket. The socket is closed, so the phone sees
            // the end of the stream instead of waiting for the rest of a
            // frame.
            if (!SendAll(cfd, frameHeader, sizeof(frameHeader)) ||
                !SendAll(cfd, packet.payload.data(), packet.payload.size())) {
                g_bRunning = 0;
                g_bConnected = 0;
                // Only the one that takes the descriptor out closes it. The
                // thread that ends the playback takes it out as well, and a
                // number that was closed twice may belong to another socket
                // by then.
                if (g_clientFd.exchange(-1, std::memory_order_acq_rel) == cfd) {
                    shutdown(cfd, SHUT_RDWR);
                    close(cfd);
                }
                break;
            }
        }
    }
    return NULL;
}

// ---- ScreenCaptureKit audio delegate ----
// Receives Float32 planar audio from the OS, converts to stereo PCM16,
// sends over the TCP socket — equivalent to Windows CaptureThread().
API_AVAILABLE(macos(13.0))
@interface AudioCaptureDelegate : NSObject <SCStreamDelegate, SCStreamOutput>
@end

@implementation AudioCaptureDelegate

- (void)stream:(SCStream*)stream
    didOutputSampleBuffer:(CMSampleBufferRef)sampleBuffer
                   ofType:(SCStreamOutputType)type {
    if (type != SCStreamOutputTypeAudio) return;
    if (!g_bRunning) return;
    // The phone has to be there. The check must not lock: the sender holds
    // the socket lock while it writes, and a write can block when the phone
    // is slow. A capture callback that waits would stall the system audio.
    if (g_clientFd.load(std::memory_order_acquire) < 0) return;

    CMFormatDescriptionRef fmt = CMSampleBufferGetFormatDescription(sampleBuffer);
    const AudioStreamBasicDescription* asbd =
        CMAudioFormatDescriptionGetStreamBasicDescription(fmt);
    if (!asbd) return;

    int numFrames = (int)CMSampleBufferGetNumSamples(sampleBuffer);
    if (numFrames <= 0) return;

    // Get the AudioBufferList.
    size_t bufListSize = 0;
    CMSampleBufferGetAudioBufferListWithRetainedBlockBuffer(
        sampleBuffer, &bufListSize, NULL, 0, NULL, NULL, 0, NULL);
    if (bufListSize == 0) return;

    AudioBufferList* abl = (AudioBufferList*)malloc(bufListSize);
    if (!abl) return;

    CMBlockBufferRef blockBuf = NULL;
    OSStatus st = CMSampleBufferGetAudioBufferListWithRetainedBlockBuffer(
        sampleBuffer, NULL, abl, bufListSize, NULL, NULL,
        kCMSampleBufferFlag_AudioBufferList_Assure16ByteAlignment, &blockBuf);

    if (st != noErr) {
        free(abl);
        if (blockBuf) CFRelease(blockBuf);
        return;
    }

    short* pcm = (short*)malloc(numFrames * 2 * sizeof(short));
    if (!pcm) {
        free(abl);
        if (blockBuf) CFRelease(blockBuf);
        return;
    }

    BOOL nonInterleaved = (asbd->mFormatFlags & kAudioFormatFlagIsNonInterleaved) != 0;

    if (nonInterleaved && abl->mNumberBuffers >= 2) {
        // Standard ScreenCaptureKit format: Float32 planar, one buffer per channel.
        const float* L = (const float*)abl->mBuffers[0].mData;
        const float* R = (const float*)abl->mBuffers[1].mData;
        for (int i = 0; i < numFrames; i++) {
            float l = L[i], r = R[i];
            if (l >  1.0f) l =  1.0f; else if (l < -1.0f) l = -1.0f;
            if (r >  1.0f) r =  1.0f; else if (r < -1.0f) r = -1.0f;
            pcm[i*2+0] = (short)(l * 32767.0f);
            pcm[i*2+1] = (short)(r * 32767.0f);
        }
    } else if (nonInterleaved && abl->mNumberBuffers == 1) {
        // Mono planar — duplicate to stereo.
        const float* M = (const float*)abl->mBuffers[0].mData;
        for (int i = 0; i < numFrames; i++) {
            float s = M[i];
            if (s >  1.0f) s =  1.0f; else if (s < -1.0f) s = -1.0f;
            short v = (short)(s * 32767.0f);
            pcm[i*2+0] = v;
            pcm[i*2+1] = v;
        }
    } else {
        // Interleaved fallback.
        const float* src = (const float*)abl->mBuffers[0].mData;
        UInt32 bytesPerFrame = asbd->mBytesPerFrame;
        int srcCh = (bytesPerFrame > 0)
            ? (int)(bytesPerFrame / sizeof(float)) : 2;
        for (int i = 0; i < numFrames; i++) {
            float l = src[i * srcCh + 0];
            float r = (srcCh > 1) ? src[i * srcCh + 1] : l;
            if (l >  1.0f) l =  1.0f; else if (l < -1.0f) l = -1.0f;
            if (r >  1.0f) r =  1.0f; else if (r < -1.0f) r = -1.0f;
            pcm[i*2+0] = (short)(l * 32767.0f);
            pcm[i*2+1] = (short)(r * 32767.0f);
        }
    }

    // The capture never waits for the phone. It puts the audio into the
    // queue and goes on; the sender takes it out when the phone has room
    // for it. The counter is kept in 32 bits, like the one on the wire, so
    // the comparison keeps working when it wraps around.
    const uint64_t seq = g_nextSeq;
    g_nextSeq = (uint64_t)(uint32_t)seq + (uint64_t)numFrames;

    audio_queue::Packet packet;
    packet.seq = (uint32_t)seq;
    packet.frameCount = (uint32_t)numFrames;
    packet.captureMonoUs = MonotonicMicros();
    packet.payload.resize((size_t)numFrames * 2 * sizeof(short));
    memcpy(packet.payload.data(), pcm, (size_t)numFrames * 2 * sizeof(short));
    g_packetQueue.push(std::move(packet));

    free(pcm);
    free(abl);
    if (blockBuf) CFRelease(blockBuf);
}

- (void)stream:(SCStream*)stream didStopWithError:(NSError*)error {
    g_bRunning = 0;
    SetNSErrorCaptureError(1205, error);
}

@end

// ============================================================
// Exported C API — identical symbols to audio_capture.dll
// ============================================================

extern "C" __attribute__((visibility("default")))
int AudioCapture_Initialize() {
    ClearCaptureError();
    // ScreenCaptureKit requires macOS 13.0.
    if (@available(macOS 13.0, *)) {
        return 1;
    }
    SetCaptureError(1001);
    return 0;
}

extern "C" __attribute__((visibility("default")))
int AudioCapture_HasPermission() {
    if (@available(macOS 13.0, *)) {
        return CGPreflightScreenCaptureAccess() ? 1 : 0;
    }
    return 0;
}

extern "C" __attribute__((visibility("default")))
int AudioCapture_RequestPermission() {
    ClearCaptureError();
    if (@available(macOS 13.0, *)) {
        if (CGPreflightScreenCaptureAccess()) return 1;
        if (CGRequestScreenCaptureAccess()) return 1;
        // CoreGraphics may keep reporting false for an allowed ScreenCaptureKit
        // app on macOS 15+. Stream startup is the authoritative check there.
        if (@available(macOS 15.0, *)) return 1;
        SetCaptureError(1002);
        return 0;
    }
    SetCaptureError(1001);
    return 0;
}

extern "C" __attribute__((visibility("default")))
int AudioCapture_Listen(int port, ConnectCallback callback) {
    ClearCaptureError();
    g_connectCallback = callback;
    g_bListening = 0;

    // Close any previous sockets so accept() unblocks immediately (matches
    // Windows behaviour — close first, wait for thread second).
    // On macos a closed descriptor does not wake a thread that waits in
    // accept(), so the socket is shut down first.
    int lfd = g_listenFd;
    if (lfd >= 0) {
        shutdown(lfd, SHUT_RDWR);
        close(lfd);
        g_listenFd = -1;
    }
    {
        // The lock keeps the socket alive while it is closed.
        std::lock_guard<std::mutex> fdLock(g_clientFdMutex);
        int cfd = g_clientFd;
        if (cfd >= 0) {
            // The thread that reads the acknowledgements waits in recv(), and
            // a closed descriptor does not wake it. The shutdown does.
            shutdown(cfd, SHUT_RDWR);
            close(cfd);
            g_clientFd = -1;
        }
    }

    // Reap previous listen thread. It comes first: the thread reads the
    // acknowledgements of the last phone, and one that arrives after the
    // reset would count as an answer of the next phone.
    if (g_listenThread != 0) {
        pthread_join(g_listenThread, NULL);
        g_listenThread = 0;
    }

    g_nextSeq = 0;
    g_packetQueue.clear();
    g_lastAck.store(0, std::memory_order_release);
    g_lastAckAtUs.store(0);

    pthread_mutex_lock(&g_listenReadyMutex);
    g_listenReady = 0;
    pthread_mutex_unlock(&g_listenReadyMutex);

    int createResult = pthread_create(
        &g_listenThread, NULL, ListenThread, (void*)(intptr_t)port);
    if (createResult != 0) {
        SetCaptureError(1104);
        return 0;
    }

    // Wait up to 5 s for ListenThread to bind and listen.
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += 5;

    pthread_mutex_lock(&g_listenReadyMutex);
    while (g_listenReady == 0) {
        if (pthread_cond_timedwait(&g_listenReadyCond, &g_listenReadyMutex, &ts) != 0) break;
    }
    int ready = g_listenReady;
    pthread_mutex_unlock(&g_listenReadyMutex);

    if (ready == 0) {
        SetCaptureError(1105);
    }
    return (ready == 1) ? 1 : 0;
}

extern "C" __attribute__((visibility("default")))
int AudioCapture_Start() {
    ClearCaptureError();
    if (@available(macOS 13.0, *)) {
        if (@available(macOS 15.0, *)) {
            // ScreenCaptureKit below performs the authoritative permission check.
        } else if (!CGPreflightScreenCaptureAccess()) {
            SetCaptureError(1002);
            return 0;
        }
        __block int success = 0;
        // The flag is written by the thread that waits for the stream and
        // read by the thread that builds it, so it is atomic.
        g_startTimedOut.store(false, std::memory_order_release);
        dispatch_semaphore_t sema = dispatch_semaphore_create(0);

        [SCShareableContent
            getShareableContentExcludingDesktopWindows:NO
            onScreenWindowsOnly:NO
            completionHandler:^(SCShareableContent* content, NSError* error) {
                if (g_startTimedOut.load(std::memory_order_acquire)) return;
                if (error || !content || content.displays.count == 0) {
                    if (error) {
                        SetNSErrorCaptureError(
                            IsScreenCapturePermissionError(error) ? 1002 : 1201,
                            error);
                    } else {
                        SetCaptureError(1202);
                    }
                    dispatch_semaphore_signal(sema);
                    return;
                }

                // Content filter: entire primary display → captures all system audio.
                SCContentFilter* filter =
                    [[SCContentFilter alloc] initWithDisplay:content.displays[0]
                                          excludingWindows:@[]];

                SCStreamConfiguration* config = [[SCStreamConfiguration alloc] init];
                config.capturesAudio              = YES;
                config.excludesCurrentProcessAudio = NO;
                config.sampleRate                 = 48000;
                config.channelCount               = 2;
                // Minimise video overhead — we only care about audio samples.
                config.width                  = 2;
                config.height                 = 2;
                config.minimumFrameInterval   = CMTimeMake(1, 1);  // 1 fps

                AudioCaptureDelegate* del = [[AudioCaptureDelegate alloc] init];
                g_delegate = del;

                SCStream* stream = [[SCStream alloc] initWithFilter:filter
                                                      configuration:config
                                                           delegate:del];
                NSError* addErr = nil;
                dispatch_queue_t q =
                    dispatch_queue_create("com.ysbing.audioshare.audio", DISPATCH_QUEUE_SERIAL);
                [stream addStreamOutput:del
                                   type:SCStreamOutputTypeAudio
                     sampleHandlerQueue:q
                                  error:&addErr];
                if (addErr) {
                    SetNSErrorCaptureError(1203, addErr);
                    // The delegate was kept to hold the stream output. The
                    // stream was not built, so nothing else holds it.
                    g_delegate = nil;
                    dispatch_semaphore_signal(sema);
                    return;
                }

                // The sender takes the audio out of the queue and writes it
                // to the phone. It writes the format header itself, so there
                // is only one writer on the socket and the header is always
                // before the first frame.
                if (g_senderThread != 0) {
                    // The sender of the last session waits in the queue when
                    // the stream ended without audio. It has to be let go,
                    // or the join waits for ever.
                    g_packetQueue.stop();
                    pthread_join(g_senderThread, NULL);
                    g_senderThread = 0;
                }
                // The stream position starts again with the session. The
                // queue counts the frames it sent, and both counters have to
                // start at the same place. What the phone said belongs to
                // the old session as well.
                g_nextSeq = 0;
                g_packetQueue.clear();
                ClearCredit();
                if (g_startTimedOut.load(std::memory_order_acquire)) {
                    // The start gave up while the stream was being built.
                    // No thread is started, or it would wait for ever.
                    dispatch_semaphore_signal(sema);
                    return;
                }
                if (pthread_create(&g_senderThread, NULL, SenderThread, NULL) != 0) {
                    g_bRunning = 0;
                    dispatch_semaphore_signal(sema);
                    return;
                }

                g_stream   = stream;

                [stream startCaptureWithCompletionHandler:^(NSError* startErr) {
                    if (startErr || g_startTimedOut.load(std::memory_order_acquire)) {
                        g_bRunning = 0;
                        g_stream   = nil;
                        if (startErr) {
                            SetNSErrorCaptureError(
                                IsScreenCapturePermissionError(startErr) ? 1002 : 1204,
                                startErr);
                        } else {
                            [stream stopCaptureWithCompletionHandler:^(NSError*) {}];
                        }
                    } else {
                        g_bRunning = 1;
                        success = 1;
                    }
                    dispatch_semaphore_signal(sema);
                }];
            }];

        long waitResult = dispatch_semaphore_wait(sema,
            dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC));
        if (waitResult != 0) {
            g_startTimedOut.store(true, std::memory_order_release);
            g_bRunning = 0;
            __strong SCStream* stream = (SCStream*)g_stream;
            if (stream) {
                [stream stopCaptureWithCompletionHandler:^(NSError*) {}];
                g_stream = nil;
            }
            SetCaptureError(1206);
        }
        return success;
    }
    SetCaptureError(1001);
    return 0;
}

extern "C" __attribute__((visibility("default")))
void AudioCapture_Stop() {
    g_bRunning = 0;
    g_bListening = 0;

    // The socket is shut down first. The sender may be stuck in a write, and
    // the shutdown is what lets it go at once: this is called from the
    // interface of the program, and waiting there freezes the window.
    int cfd = g_clientFd.exchange(-1, std::memory_order_acq_rel);
    if (cfd >= 0) {
        // The thread that reads the acknowledgements waits in recv(), and
        // a closed descriptor does not wake it. The shutdown does.
        shutdown(cfd, SHUT_RDWR);
    }

    // The sender waits in the queue. The stop lets it go, so it does not
    // wait for the next session.
    g_packetQueue.stop();
    if (g_senderThread != 0) {
        pthread_join(g_senderThread, NULL);
        g_senderThread = 0;
    }

    if (cfd >= 0) {
        // The descriptor is closed after the sender is gone, so the number
        // cannot be given to another socket while the sender still uses it.
        close(cfd);
    }
    int lfd = g_listenFd;
    if (lfd >= 0) {
        shutdown(lfd, SHUT_RDWR);
        close(lfd);
        g_listenFd = -1;
    }

    if (@available(macOS 13.0, *)) {
        __strong SCStream* stream = (SCStream*)g_stream;
        if (stream) {
            [stream stopCaptureWithCompletionHandler:^(NSError*) {}];
            g_stream   = nil;
            g_delegate = nil;
        }
    }
}

extern "C" __attribute__((visibility("default")))
void AudioCapture_Cleanup() {
    AudioCapture_Stop();
    if (g_listenThread != 0) {
        pthread_join(g_listenThread, NULL);
        g_listenThread = 0;
    }
    g_connectCallback  = NULL;
    g_bConnected       = 0;
    g_connectCodeBuf[0] = '\0';
}

extern "C" __attribute__((visibility("default")))
int AudioCapture_GetLastErrorCode() {
    pthread_mutex_lock(&g_errorMutex);
    int code = g_lastErrorCode;
    pthread_mutex_unlock(&g_errorMutex);
    return code;
}

extern "C" __attribute__((visibility("default")))
const char* AudioCapture_GetLastErrorMessage() {
    pthread_mutex_lock(&g_errorMutex);
    snprintf(g_errorMessageSnapshot, sizeof(g_errorMessageSnapshot), "%s",
        g_lastErrorMessage);
    pthread_mutex_unlock(&g_errorMutex);
    return g_errorMessageSnapshot;
}

extern "C" __attribute__((visibility("default")))
void AudioCapture_ClearLastError() {
    ClearCaptureError();
}

extern "C" __attribute__((visibility("default")))
int AudioCapture_IsConnected(char* outBuf, int bufSize) {
    if (!g_bConnected) return 0;
    if (outBuf && bufSize > 0) {
        int len = (int)strlen(g_connectCodeBuf);
        if (len >= bufSize) len = bufSize - 1;
        memcpy(outBuf, g_connectCodeBuf, len);
        outBuf[len] = '\0';
    }
    return 1;
}
