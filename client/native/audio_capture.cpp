#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <mmreg.h>
#include <mmsystem.h>
#include <avrt.h>
#include <sysinfoapi.h>
#include <stdint.h>
#include <string.h>

#include <atomic>
#include <vector>

#include "audio_queue.h"
#include "stream_protocol.h"

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "avrt.lib")

static IMMDeviceEnumerator* g_pEnumerator = NULL;
static IAudioClient* g_pAudioClient = NULL;
static IAudioCaptureClient* g_pCaptureClient = NULL;
static HANDLE g_hCaptureThread = NULL;
static HANDLE g_hListenThread = NULL;
static HANDLE g_hSenderThread = NULL;
static HANDLE g_hCaptureEvent = NULL;
static volatile BOOL g_bRunning = FALSE;
static volatile BOOL g_bListening = FALSE;
static int g_nChannels = 2;
static BOOL g_bPcmOutput = FALSE;
static BOOL g_bEventDriven = FALSE;
static UINT32 g_nSampleRate = 48000;

static SOCKET g_listenSocket = INVALID_SOCKET;
static std::atomic<SOCKET> g_clientSocket{INVALID_SOCKET};
// Set while a new session begins, so that a sender which is still waiting
// for the phone of the session before goes away.
static std::atomic<bool> g_senderAbandoned{false};
static WSADATA g_wsaData;
static HANDLE g_hListenReady = NULL;
static BOOL g_bWsaInitialized = FALSE;
static BOOL g_bConnected = FALSE;
static char g_connectCodeBuf[256] = {0};

// The socket buffer only has to hold the audio that is on its way. The phone
// acknowledges what it has played and the sender waits for that
// acknowledgement, so a bigger buffer would only add delay. 4 KB are about
// 20 ms of audio.
static const int kSocketAudioBufferBytes = 4 * 1024;

// The frames the phone has received and the frames that wait in its jitter
// buffer, in a single number. The two belong to the same acknowledgement,
// and two numbers read separately could come from two different
// acknowledgements.
static std::atomic<uint64_t> g_lastAck(0);
// The moment the last acknowledgement arrived.
static std::atomic<uint64_t> g_lastAckAtUs(0);

// Callback to notify Dart that a client connected (passes connectCode)
typedef void (*ConnectCallback)(const char* connectCode);
static ConnectCallback g_connectCallback = NULL;

const CLSID CLSID_MMDeviceEnumerator_Local = __uuidof(MMDeviceEnumerator);
const IID IID_IMMDeviceEnumerator_Local = __uuidof(IMMDeviceEnumerator);
const IID IID_IAudioClient_Local = __uuidof(IAudioClient);
const IID IID_IAudioCaptureClient_Local = __uuidof(IAudioCaptureClient);

static bool SendAll(SOCKET sock, const char* data, int len) {
    while (len > 0) {
        if (sock == INVALID_SOCKET) return false;
        int sent = send(sock, data, len, 0);
        if (sent <= 0) return false;
        data += sent;
        len -= sent;
    }
    return true;
}

// A clock that only goes forward. The timeouts must not react to a change
// of the system time: a step of the clock would stop the stream.
static uint64_t MonotonicNowMicros() {
    LARGE_INTEGER freq;
    LARGE_INTEGER counter;
    if (!QueryPerformanceFrequency(&freq) || freq.QuadPart <= 0) return 0;
    QueryPerformanceCounter(&counter);
    // The multiplication is split, so it cannot overflow.
    return (uint64_t)(counter.QuadPart / freq.QuadPart) * 1000000ULL +
           (uint64_t)((counter.QuadPart % freq.QuadPart) * 1000000LL / freq.QuadPart);
}

// The slack between the margin and the age limit of the queue.
//
// The age limit has to be longer than the margin: the sender waits at most
// a margin's worth of time for the phone, and the audio that waits for the
// window has not become old. The slack covers the answer that is still on
// its way and the jitter of the device.
constexpr uint32_t kQueueAgeSlackMs = 10;

// How old the audio in the queue may be before it is dropped.
//
// The age is only a little longer than the margin. The queue is what keeps
// the stream smooth, but the audio that waits there is heard late, and it
// waits there for good. The limit therefore follows the margin: the margin
// plus a slack of 10 ms for the answer that is still on its way.
static uint64_t QueueMaxAgeUs() {
    const uint32_t slack =
        (uint32_t)((double) g_nSampleRate * kQueueAgeSlackMs / 1000.0);
    const uint32_t frames = stream_protocol::kCreditMarginFrames + slack;
    return (uint64_t) frames * 1000000ULL / (uint64_t) g_nSampleRate;
}

namespace {

// ---- The queue between the capture thread and the sender thread ----
// The code is shared with macOS, see audio_queue.h.

// Reads what the phone told the computer the last time it acknowledged.
// The sender waits for the phone, and the phone answers while it waits, so
// the answer is read again on every turn. A number that was read once would
// stop the stream for good.
static void QueueCredit(void* user, audio_queue::Credit* credit) {
    (void) user;
    const uint64_t ack = g_lastAck.load(std::memory_order_acquire);
    credit->receivedFrames = ack & 0xFFFFFFFFULL;
    credit->jitter = ack >> 32;
    credit->ackAtUs = g_lastAckAtUs.load(std::memory_order_relaxed);
    credit->nowUs = MonotonicNowMicros();
    credit->marginFrames = stream_protocol::kCreditMarginFrames;
    credit->queueMaxAgeUs = QueueMaxAgeUs();
}

// Forgets what the phone said. The queue counts the frames it sent from
// zero again, and the two counts have to start at the same place.
static void ClearCredit() {
    g_lastAck.store(0, std::memory_order_relaxed);
    g_lastAckAtUs.store(0, std::memory_order_relaxed);
}

static audio_queue::PacketQueue g_packetQueue(&QueueCredit, NULL);

}  // namespace

// ---- Sender thread: writes the frames to the socket ----
static DWORD WINAPI SenderThread(LPVOID lpParam) {
    // The sender must never take the CPU away from the capture thread.
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

    // The phone has to be there before the first byte goes out: the format
    // header comes first, and without it the phone does not open its output.
    SOCKET sock = INVALID_SOCKET;
    for (int i = 0; i < 600; i++) {
        sock = g_clientSocket.load(std::memory_order_acquire);
        if (sock != INVALID_SOCKET) break;
        // A new session brings its own sender. Two senders on one socket
        // would both write a format header and tear the stream apart.
        if (g_senderAbandoned.load(std::memory_order_acquire)) return 0;
        Sleep(10);
    }
    // The capture stops when no phone is there. Otherwise it keeps filling
    // a queue that nobody empties, and it drops a packet for every period.
    if (sock == INVALID_SOCKET) {
        g_bRunning = FALSE;
        return 0;
    }

    // The format header tells the phone how to open the output. It comes
    // before the first frame.
    uint8_t header[stream_protocol::kFormatHeaderBytes];
    stream_protocol::writeFormatHeader(header, g_nSampleRate, 2, 16,
                                       2 * (int)sizeof(short));
    if (!SendAll(sock, (const char*)header, (int)sizeof(header))) {
        g_bRunning = FALSE;
        return 0;
    }

    for (;;) {
        audio_queue::Packet packet;
        if (!g_packetQueue.pop(packet)) break;

        sock = g_clientSocket.load(std::memory_order_acquire);
        if (sock == INVALID_SOCKET) break;

        uint8_t frameHeader[stream_protocol::kFrameHeaderBytes];
        stream_protocol::writeFrameHeader(frameHeader, packet.seq,
                                          packet.frameCount);
        // When the phone is gone, the stream stops instead of spinning on a
        // broken socket. The socket is closed as well, so the phone sees the
        // end of the stream instead of waiting for the rest of a frame.
        if (!SendAll(sock, (const char*)frameHeader, (int)sizeof(frameHeader)) ||
            !SendAll(sock, (const char*)packet.payload.data(),
                     (int)packet.payload.size())) {
            // Only the one that takes its own socket out closes it. A
            // sender that was stuck in a send while the session ended may
            // find the socket of the next phone there, and that one is not
            // its own.
            SOCKET expected = sock;
            if (g_clientSocket.compare_exchange_strong(expected, INVALID_SOCKET)) {
                closesocket(sock);
            }
            g_bConnected = FALSE;
            // The capture stops as well. Otherwise it keeps filling a queue
            // that nobody empties, and it drops a packet for every period.
            g_bRunning = FALSE;
            break;
        }
    }

    return 0;
}

// ---- Listen thread: accepts the connection and reads the acknowledgements ----
static DWORD WINAPI ListenThread(LPVOID lpParam) {
    int port = (int)(intptr_t)lpParam;

    // The sender waits for the acknowledgements that are read here. A late
    // answer closes the window, and the audio in the queue gets old while
    // the sender waits.
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

    g_listenSocket = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (g_listenSocket == INVALID_SOCKET) return 1;

    int opt = 1;
    setsockopt(g_listenSocket, SOL_SOCKET, SO_REUSEADDR, (const char*)&opt, sizeof(opt));

    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons((u_short)port);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);

    if (bind(g_listenSocket, (sockaddr*)&addr, sizeof(addr)) == SOCKET_ERROR) {
        closesocket(g_listenSocket);
        g_listenSocket = INVALID_SOCKET;
        if (g_hListenReady) SetEvent(g_hListenReady);
        return 1;
    }

    if (listen(g_listenSocket, 1) == SOCKET_ERROR) {
        closesocket(g_listenSocket);
        g_listenSocket = INVALID_SOCKET;
        if (g_hListenReady) SetEvent(g_hListenReady);
        return 1;
    }

    g_bListening = TRUE;
    if (g_hListenReady) SetEvent(g_hListenReady);

    while (g_bListening) {
        sockaddr_in clientAddr = {};
        int addrLen = sizeof(clientAddr);
        SOCKET client = accept(g_listenSocket, (sockaddr*)&clientAddr, &addrLen);
        if (client == INVALID_SOCKET) break;

        int sndbuf = kSocketAudioBufferBytes;
        setsockopt(client, SOL_SOCKET, SO_SNDBUF, (const char*)&sndbuf, sizeof(sndbuf));
        setsockopt(client, IPPROTO_TCP, TCP_NODELAY, (const char*)&opt, sizeof(opt));
        // A phone that stops reading must not block the sender for ever.
        DWORD sendTimeoutMs = 1000;
        setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, (const char*)&sendTimeoutMs,
                   sizeof(sendTimeoutMs));
        g_clientSocket.store(client, std::memory_order_release);

        // The connect code comes first, terminated by a newline. Everything
        // after it are the acknowledgements of the phone.
        char buf[512];
        uint8_t acc[512];
        int codeLen = 0;
        int accLen = 0;
        BOOL codeDone = FALSE;
        BOOL haveCode = FALSE;
        // The code of the last session must not be reported again: a peer
        // that connects and hangs up would look like the phone.
        g_connectCodeBuf[0] = '\0';
        g_bConnected = FALSE;
        while (!codeDone) {
            int n = recv(client, buf + codeLen, (int)(sizeof(buf) - 1 - codeLen), 0);
            if (n <= 0) break;
            codeLen += n;
            buf[codeLen] = '\0';
            char* newline = strchr(buf, '\n');
            if (newline) {
                *newline = '\0';
                codeDone = TRUE;
                int codeBytes = (int)(newline - buf);
                // The code is copied into a fixed buffer. A longer one is cut
                // off, so a peer cannot write past the end of it.
                if (codeBytes > (int)sizeof(g_connectCodeBuf) - 1) {
                    codeBytes = (int)sizeof(g_connectCodeBuf) - 1;
                }
                memcpy(g_connectCodeBuf, buf, (size_t)codeBytes);
                g_connectCodeBuf[codeBytes] = '\0';
                haveCode = TRUE;
                // The rest of the buffer already holds acknowledgements.
                accLen = codeLen - (int)(newline - buf) - 1;
                if (accLen > 0) memcpy(acc, newline + 1, (size_t)accLen);
                break;
            }
            if (codeLen >= (int)sizeof(buf) - 1) {
                codeDone = TRUE;
                int codeBytes = codeLen;
                if (codeBytes > (int)sizeof(g_connectCodeBuf) - 1) {
                    codeBytes = (int)sizeof(g_connectCodeBuf) - 1;
                }
                memcpy(g_connectCodeBuf, buf, (size_t)codeBytes);
                g_connectCodeBuf[codeBytes] = '\0';
                haveCode = TRUE;
                break;
            }
        }
        if (haveCode && g_connectCodeBuf[0] != '\0') {
            g_bConnected = TRUE;
            if (g_connectCallback) {
                g_connectCallback(g_connectCodeBuf);
            }
        }

        // Read the acknowledgements. They say how much audio the phone has
        // received and how much waits in its jitter buffer, and the sender
        // waits for them, so the audio on its way stays bounded.
        while (g_bListening) {
            int n = recv(client, (char*)(acc + accLen), (int)(sizeof(acc) - accLen), 0);
            if (n <= 0) break;
            accLen += n;
            int off = 0;
            while (accLen - off >= stream_protocol::kAckBytes) {
                if (stream_protocol::getU32(acc + off) == stream_protocol::kAckMagic) {
                    const uint32_t received = stream_protocol::getU32(acc + off + 4);
                    const uint32_t jitter = stream_protocol::getU32(acc + off + 8);
                    const uint64_t nowUs = MonotonicNowMicros();
                    // The time is written before the number. The number is
                    // the point where the sender synchronises, so the sender
                    // then sees the time of the same acknowledgement and not
                    // the time of the one before.
                    g_lastAckAtUs.store(nowUs, std::memory_order_relaxed);
                    g_lastAck.store(((uint64_t) jitter << 32) | received,
                                    std::memory_order_release);
                    // The sender waits for the credit. Waking it here saves
                    // the time it would spend polling for the answer.
                    g_packetQueue.notifyCredit();
                    off += stream_protocol::kAckBytes;
                } else {
                    // Not an acknowledgement: drop a byte and look again.
                    off += 1;
                }
            }
            accLen -= off;
            if (accLen > 0) memmove(acc, acc + off, (size_t)accLen);
        }

        break; // Only handle one connection
    }

    return 0;
}

// ---- Capture thread: reads WASAPI audio, converts to stereo PCM16 ----
static DWORD WINAPI CaptureThread(LPVOID lpParam) {
    HRESULT hr;
    UINT32 packetLength = 0;
    BYTE* pData;
    UINT32 numFramesAvailable;
    DWORD flags;

    // The engine hands the packets over at the period rate, and the thread
    // that picks them up has to be scheduled on time. The multimedia class
    // scheduler reserves the slots for it.
    DWORD taskIndex = 0;
    HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);

    // Set 1ms timer resolution: Sleep(1) will sleep ~1ms instead of ~15.6ms (default).
    // Without this, audio is sent in large 15ms bursts that underrun the Android AudioTrack.
    timeBeginPeriod(1);

    // Pre-allocate output buffer: stereo PCM16, max 1 second
    const int kMaxFrames = 48000;
    short* outBuf = new short[kMaxFrames * 2];
    int64_t totalFrames = 0;

    while (g_bRunning) {
        if (g_bEventDriven && g_hCaptureEvent) {
            // The engine signals the event when a period is ready. The wait
            // has a timeout, so a signal that is missed costs a little delay
            // but no audio.
            WaitForSingleObject(g_hCaptureEvent, 20);
        } else {
            Sleep(1);
        }
        if (!g_pCaptureClient || !g_bRunning) break;

        hr = g_pCaptureClient->GetNextPacketSize(&packetLength);
        if (FAILED(hr)) break;

        while (packetLength != 0 && g_bRunning) {
            hr = g_pCaptureClient->GetBuffer(&pData, &numFramesAvailable, &flags, NULL, NULL);
            if (FAILED(hr)) break;

            int nFrames = (int)numFramesAvailable;
            if (nFrames > kMaxFrames) nFrames = kMaxFrames;

            bool isSilent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0 || pData == NULL;

            if (isSilent) {
                memset(outBuf, 0, nFrames * 2 * sizeof(short));
            } else if (g_bPcmOutput) {
                // WASAPI delivered PCM16 — extract first 2 channels if surround
                const short* src = (const short*)pData;
                if (g_nChannels == 2) {
                    memcpy(outBuf, src, nFrames * 2 * sizeof(short));
                } else {
                    for (int i = 0; i < nFrames; i++) {
                        outBuf[i * 2 + 0] = src[i * g_nChannels + 0]; // L
                        outBuf[i * 2 + 1] = src[i * g_nChannels + 1]; // R
                    }
                }
            } else {
                // WASAPI delivered float32 — convert to PCM16, downmix if surround
                const float* src = (const float*)pData;
                if (g_nChannels == 2) {
                    for (int i = 0; i < nFrames * 2; i++) {
                        float s = src[i];
                        if (s > 1.0f) s = 1.0f;
                        else if (s < -1.0f) s = -1.0f;
                        outBuf[i] = (short)(s * 32767.0f);
                    }
                } else {
                    for (int i = 0; i < nFrames; i++) {
                        float l = src[i * g_nChannels + 0];
                        float r = src[i * g_nChannels + 1];
                        if (l > 1.0f) l = 1.0f; else if (l < -1.0f) l = -1.0f;
                        if (r > 1.0f) r = 1.0f; else if (r < -1.0f) r = -1.0f;
                        outBuf[i * 2 + 0] = (short)(l * 32767.0f);
                        outBuf[i * 2 + 1] = (short)(r * 32767.0f);
                    }
                }
            }

            // Release WASAPI buffer immediately so the engine can continue capturing
            // while the sender does the network send (avoids DATA_DISCONTINUITY under load).
            g_pCaptureClient->ReleaseBuffer(numFramesAvailable);

            // Hand the packet over to the sender thread. The capture thread
            // never waits for the network, so a slow phone cannot break the
            // capture.
            audio_queue::Packet packet;
            packet.seq = (uint32_t)totalFrames;
            packet.frameCount = (uint32_t)nFrames;
            packet.captureMonoUs = MonotonicNowMicros();
            const size_t payloadBytes = (size_t)nFrames * 2 * sizeof(short);
            packet.payload.resize(payloadBytes);
            memcpy(packet.payload.data(), outBuf, payloadBytes);
            g_packetQueue.push(std::move(packet));

            totalFrames += nFrames;

            hr = g_pCaptureClient->GetNextPacketSize(&packetLength);
            if (FAILED(hr)) break;
        }
    }

    timeEndPeriod(1);
    delete[] outBuf;
    if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
    return 0;
}

extern "C" __declspec(dllexport) int AudioCapture_Initialize() {
    g_nChannels = 2;
    g_bPcmOutput = FALSE;
    g_bEventDriven = FALSE;

    HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (FAILED(hr) && hr != RPC_E_CHANGED_MODE) return 0;

    hr = CoCreateInstance(CLSID_MMDeviceEnumerator_Local, NULL, CLSCTX_ALL,
        IID_IMMDeviceEnumerator_Local, (void**)&g_pEnumerator);
    if (FAILED(hr)) return 0;

    IMMDevice* pDevice = NULL;
    hr = g_pEnumerator->GetDefaultAudioEndpoint(eRender, eConsole, &pDevice);
    if (FAILED(hr)) { g_pEnumerator->Release(); g_pEnumerator = NULL; return 0; }

    hr = pDevice->Activate(IID_IAudioClient_Local, CLSCTX_ALL, NULL, (void**)&g_pAudioClient);
    if (FAILED(hr)) { pDevice->Release(); return 0; }

    WAVEFORMATEX* pwfx = NULL;
    hr = g_pAudioClient->GetMixFormat(&pwfx);
    if (FAILED(hr)) { g_pAudioClient->Release(); g_pAudioClient = NULL; pDevice->Release(); return 0; }

    // First attempt: request exactly what Android needs — stereo PCM16 at 48kHz.
    // WASAPI shared mode will resample/downmix from the device's native format.
    // This avoids sample-rate drift (e.g. 44.1kHz source -> 48kHz playback) that
    // causes periodic buffer underruns every ~2 seconds.
    WAVEFORMATEXTENSIBLE targetFmt = {};
    targetFmt.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    targetFmt.Format.nChannels = 2;
    targetFmt.Format.nSamplesPerSec = 48000;
    targetFmt.Format.wBitsPerSample = 16;
    targetFmt.Format.nBlockAlign = 2 * 2;
    targetFmt.Format.nAvgBytesPerSec = 48000 * 2 * 2;
    targetFmt.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    targetFmt.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
    targetFmt.Samples.wValidBitsPerSample = 16;
    targetFmt.dwChannelMask = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;

    // The event driven capture hands the packets over as soon as they are
    // ready. The event is only a hint: the capture thread also looks at the
    // buffer on its own, so a signal that is missed costs a little delay but
    // no audio.
    g_hCaptureEvent = CreateEvent(NULL, FALSE, FALSE, NULL);

    DWORD initFlags = AUDCLNT_STREAMFLAGS_LOOPBACK;
    if (g_hCaptureEvent) initFlags |= AUDCLNT_STREAMFLAGS_EVENTCALLBACK;

    hr = g_pAudioClient->Initialize(AUDCLNT_SHAREMODE_SHARED, initFlags,
        0, 0, (WAVEFORMATEX*)&targetFmt, NULL);
    // The event the engine signals when a period is ready. A driver that
    // refuses it is not a reason to start over: the client is already
    // initialized and cannot be initialized a second time. The capture
    // thread then looks at the buffer on its own.
    bool eventDriven = false;
    if (SUCCEEDED(hr) && g_hCaptureEvent) {
        eventDriven = SUCCEEDED(g_pAudioClient->SetEventHandle(g_hCaptureEvent));
    }
    if (SUCCEEDED(hr)) {
        g_nChannels = 2;
        g_nSampleRate = 48000;
        g_bPcmOutput = TRUE;
        g_bEventDriven = eventDriven;
    } else {
        // The event driven mode is not available everywhere: fall back to the
        // plain one and to the mix format of the device.
        hr = g_pAudioClient->Initialize(AUDCLNT_SHAREMODE_SHARED,
            AUDCLNT_STREAMFLAGS_LOOPBACK, 0, 0, (WAVEFORMATEX*)&targetFmt, NULL);
        if (SUCCEEDED(hr)) {
            g_nChannels = 2;
            g_nSampleRate = 48000;
            g_bPcmOutput = TRUE;
            g_bEventDriven = FALSE;
        } else {
            g_nChannels = pwfx->nChannels;
            g_nSampleRate = pwfx->nSamplesPerSec;
            hr = g_pAudioClient->Initialize(AUDCLNT_SHAREMODE_SHARED,
                AUDCLNT_STREAMFLAGS_LOOPBACK, 0, 0, pwfx, NULL);
            g_bPcmOutput = FALSE;  // CaptureThread will convert float32->PCM16
            g_bEventDriven = FALSE;
        }
    }

    CoTaskMemFree(pwfx);
    pDevice->Release();

    if (FAILED(hr)) {
        g_pAudioClient->Release();
        g_pAudioClient = NULL;
        return 0;
    }

    UINT32 bufferFrameCount;
    hr = g_pAudioClient->GetBufferSize(&bufferFrameCount);
    if (FAILED(hr)) return 0;

    hr = g_pAudioClient->GetService(IID_IAudioCaptureClient_Local, (void**)&g_pCaptureClient);
    if (FAILED(hr)) return 0;

    return 1;
}

// Start listening for Android connection on given port
extern "C" __declspec(dllexport) int AudioCapture_Listen(int port, ConnectCallback callback) {
    g_connectCallback = callback;
    g_bListening = FALSE;

    // Close sockets FIRST so accept() in ListenThread unblocks immediately,
    // then wait for the thread. Closing after the wait caused a 2s timeout
    // every reconnect (accept() never returns while socket is still open).
    SOCKET client = g_clientSocket.exchange(INVALID_SOCKET);
    if (client != INVALID_SOCKET) {
        closesocket(client);
    }
    if (g_listenSocket != INVALID_SOCKET) {
        closesocket(g_listenSocket);
        g_listenSocket = INVALID_SOCKET;
    }
    // A sender that still waits for the phone of the session before this one
    // has to go now: it would take the socket of the next phone.
    g_senderAbandoned.store(true, std::memory_order_release);
    // Reap the old capture thread handle if AudioCapture_Stop was called
    // (it doesn't wait, so the handle may still be open). By the time
    // Listen is called the thread has had time to exit naturally.
    if (g_hCaptureThread) {
        WaitForSingleObject(g_hCaptureThread, 500);
        CloseHandle(g_hCaptureThread);
        g_hCaptureThread = NULL;
    }
    if (g_hSenderThread) {
        WaitForSingleObject(g_hSenderThread, 500);
        CloseHandle(g_hSenderThread);
        g_hSenderThread = NULL;
    }
    if (g_hListenThread) {
        WaitForSingleObject(g_hListenThread, 2000);
        CloseHandle(g_hListenThread);
        g_hListenThread = NULL;
    }
    g_senderAbandoned.store(false, std::memory_order_release);

    g_packetQueue.clear();
    ClearCredit();

    WSAStartup(MAKEWORD(2, 2), &g_wsaData);
    g_bWsaInitialized = TRUE;

    if (g_hListenReady) {
        CloseHandle(g_hListenReady);
    }
    g_hListenReady = CreateEvent(NULL, TRUE, FALSE, NULL);
    if (!g_hListenReady) return 0;

    g_hListenThread = CreateThread(NULL, 0, ListenThread, (LPVOID)(intptr_t)port, 0, NULL);
    if (!g_hListenThread) {
        CloseHandle(g_hListenReady);
        g_hListenReady = NULL;
        return 0;
    }

    // Wait for listen thread to bind and start listening
    DWORD waitResult = WaitForSingleObject(g_hListenReady, 5000);
    CloseHandle(g_hListenReady);
    g_hListenReady = NULL;

    if (waitResult != WAIT_OBJECT_0 || !g_bListening) {
        return 0;
    }

    return 1;
}

// Start audio capture (call after Listen accepted connection)
extern "C" __declspec(dllexport) int AudioCapture_Start() {
    if (!g_pAudioClient) return 0;

    // A queue that was stopped by an earlier session would send nothing at
    // all, without a word of complaint. What the phone said belongs to that
    // session as well.
    g_packetQueue.clear();
    ClearCredit();

    HRESULT hr = g_pAudioClient->Start();
    if (FAILED(hr)) return 0;

    g_bRunning = TRUE;
    g_hCaptureThread = CreateThread(NULL, 0, CaptureThread, NULL, 0, NULL);
    if (!g_hCaptureThread) {
        g_bRunning = FALSE;
        g_pAudioClient->Stop();
        return 0;
    }

    g_hSenderThread = CreateThread(NULL, 0, SenderThread, NULL, 0, NULL);
    if (!g_hSenderThread) {
        g_bRunning = FALSE;
        g_pAudioClient->Stop();
        return 0;
    }

    return 1;
}

extern "C" __declspec(dllexport) void AudioCapture_Stop() {
    // Signal threads to exit — do NOT wait here. This is called from the Dart
    // UI thread via FFI; blocking it (WaitForSingleObject) freezes Flutter
    // rendering. Threads exit on their own: CaptureThread checks g_bRunning
    // every 1ms, ListenThread unblocks when sockets are closed below.
    g_bRunning = FALSE;
    g_bListening = FALSE;

    // Close sockets so blocked accept()/send() return immediately.
    SOCKET client = g_clientSocket.exchange(INVALID_SOCKET);
    if (client != INVALID_SOCKET) {
        closesocket(client);
    }
    if (g_listenSocket != INVALID_SOCKET) {
        closesocket(g_listenSocket);
        g_listenSocket = INVALID_SOCKET;
    }

    // Stop WASAPI so CaptureThread stops receiving data.
    if (g_pAudioClient) {
        g_pAudioClient->Stop();
    }

    // Let the sender thread go. It waits for the queue, not for the socket,
    // so it has to be told.
    g_packetQueue.stop();

    // Thread handles (g_hCaptureThread, g_hListenThread) are closed in the
    // next AudioCapture_Listen or AudioCapture_Cleanup call, by which time
    // the threads have had ample time to exit naturally.
}

extern "C" __declspec(dllexport) void AudioCapture_Cleanup() {
    AudioCapture_Stop();

    // On cleanup (app exit) we CAN wait — threads should exit within ms.
    if (g_hCaptureThread) {
        WaitForSingleObject(g_hCaptureThread, 1000);
        CloseHandle(g_hCaptureThread);
        g_hCaptureThread = NULL;
    }
    if (g_hSenderThread) {
        WaitForSingleObject(g_hSenderThread, 1000);
        CloseHandle(g_hSenderThread);
        g_hSenderThread = NULL;
    }
    if (g_hListenThread) {
        WaitForSingleObject(g_hListenThread, 1000);
        CloseHandle(g_hListenThread);
        g_hListenThread = NULL;
    }
    if (g_hCaptureEvent) {
        CloseHandle(g_hCaptureEvent);
        g_hCaptureEvent = NULL;
    }
    if (g_bWsaInitialized) {
        WSACleanup();
        g_bWsaInitialized = FALSE;
    }

    if (g_pCaptureClient) {
        g_pCaptureClient->Release();
        g_pCaptureClient = NULL;
    }
    if (g_pAudioClient) {
        g_pAudioClient->Release();
        g_pAudioClient = NULL;
    }
    if (g_pEnumerator) {
        g_pEnumerator->Release();
        g_pEnumerator = NULL;
    }

    g_connectCallback = NULL;
    g_bConnected = FALSE;
    g_connectCodeBuf[0] = '\0';
}

// Poll: returns 1 if a client has connected and provides the connect code
extern "C" __declspec(dllexport) int AudioCapture_IsConnected(char* outBuf, int bufSize) {
    if (!g_bConnected) return 0;
    if (outBuf && bufSize > 0) {
        int len = (int)strlen(g_connectCodeBuf);
        if (len >= bufSize) len = bufSize - 1;
        memcpy(outBuf, g_connectCodeBuf, len);
        outBuf[len] = '\0';
    }
    return 1;
}
