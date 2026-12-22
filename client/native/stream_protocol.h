#pragma once

#include <stdint.h>

// The wire format of the AudioShare audio stream.
//
// The stream starts with a format header, followed by frames. Every frame
// carries a header that says where in the stream it belongs. That lets the
// phone know how much audio is still on its way, and lets it drop the parts
// that fell behind instead of playing them late.
//
//   format header (16 bytes)
//     u32 magic        kStreamMagic
//     u32 sampleRate
//     u16 channels
//     u16 bitsPerSample
//     u32 frameBytes   bytes per PCM frame
//
//   frame header (8 bytes) followed by the payload
//     u32 seq          the index of the first PCM frame in the payload
//     u32 frameCount   the number of PCM frames in the payload
//
//   acknowledgement (12 bytes), sent by the phone
//     u32 magic        kAckMagic
//     u32 received     the frames the phone has received
//     u32 jitter       the frames that wait in the jitter buffer of the phone
//
// The same constants are mirrored in
// server/src/main/java/com/ysbing/audioshare/StreamProtocol.java.

namespace stream_protocol {

constexpr uint32_t kStreamMagic = 0x43485341u;  // "ASHC"
constexpr uint32_t kAckMagic = 0x41485343u;      // "CSHA"

constexpr int kFormatHeaderBytes = 16;
constexpr int kFrameHeaderBytes = 8;
constexpr int kAckBytes = 12;

// The audio that may be on its way to the phone at the same time: the
// frames that wait in the socket and the frames that wait in the jitter
// buffer of the phone. The phone tells the computer both numbers with every
// acknowledgement, and the computer sends only while their sum stays below
// the margin.
//
// The audio the phone wrote to its output is not on its way any more. How
// much of it waits there is the phone's own decision, and the computer
// cannot make it shorter.
//
// The frames are counted at 48 kHz: 48 frames are a millisecond.
//
// The margin has to be longer than the time the sender waits for the phone.
// The sender waits when the window is closed, and the window is closed
// whenever the phone holds a little more than the margin allows. A margin
// that is shorter than the age limit of the queue drops audio that was only
// waiting for the window, and every hole widens the window again.
//
// The margin is also the size of the buffer that the phone keeps filled: the
// phone reads the audio as fast as it arrives and writes it to the output as
// fast as the output takes it. The audio that is on its way but not written
// yet waits in the jitter buffer of the phone, and the phone cannot get rid
// of it. A big margin therefore means that the phone holds a big buffer of
// audio, and every millisecond in it is heard late. The measurements show
// the jitter buffer of the phone sitting at the size of the margin.
//
// 30 ms: this is where the measurements put the knee of the curve. With
// 20 ms the total latency is the same (96 ms against 95 ms) but the
// computer drops 31 blocks in 45 seconds and the phone runs dry 47 times;
// with 40 ms the sound is as good, but the total latency is 107 ms.
// A smaller margin does not buy a smaller delay: the phone's jitter buffer
// gets smaller, but the audio then waits longer in the queue of the
// computer, and the two cancel each other out.
constexpr uint32_t kCreditMarginFrames = 480 * 3;

// When the phone stops acknowledging, the window opens again after a short
// while. A hiccup on the phone must not silence the stream. The window is
// still bounded, so the phone does not drown in audio. 60 ms.
constexpr uint32_t kFailOpenFrames = 480 * 6;

// The most audio the computer keeps in its queue between the capture thread
// and the sender thread.
//
// The queue is the room for a phone that falls behind for a moment. How much
// audio waits in it is normally decided by the age of that audio (see
// audio_queue.h), not by this number: audio that is too old is dropped, so
// the delay cannot grow for good. This number is the last guard. It matters
// only when the sender cannot look at the age at all, because it is stuck
// in a write to a phone that does not read: 80 ms is then what the capture
// may pile up before the oldest audio is dropped.
constexpr uint32_t kMaxQueuedFrames = 480 * 8;

inline void putU32(uint8_t* buf, uint32_t value) {
    buf[0] = (uint8_t)(value & 0xFF);
    buf[1] = (uint8_t)((value >> 8) & 0xFF);
    buf[2] = (uint8_t)((value >> 16) & 0xFF);
    buf[3] = (uint8_t)((value >> 24) & 0xFF);
}

inline void putU16(uint8_t* buf, uint16_t value) {
    buf[0] = (uint8_t)(value & 0xFF);
    buf[1] = (uint8_t)((value >> 8) & 0xFF);
}

inline uint32_t getU32(const uint8_t* buf) {
    return (uint32_t)buf[0] | ((uint32_t)buf[1] << 8) |
           ((uint32_t)buf[2] << 16) | ((uint32_t)buf[3] << 24);
}

inline void writeFormatHeader(uint8_t* buf, uint32_t sampleRate,
                              uint16_t channels, uint16_t bitsPerSample,
                              uint32_t frameBytes) {
    putU32(buf + 0, kStreamMagic);
    putU32(buf + 4, sampleRate);
    putU16(buf + 8, channels);
    putU16(buf + 10, bitsPerSample);
    putU32(buf + 12, frameBytes);
}

inline void writeFrameHeader(uint8_t* buf, uint32_t seq, uint32_t frameCount) {
    putU32(buf + 0, seq);
    putU32(buf + 4, frameCount);
}

}  // namespace stream_protocol
