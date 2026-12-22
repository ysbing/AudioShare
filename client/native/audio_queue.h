#pragma once

// The queue between the capture and the sender.
//
// The capture thread puts the audio it captured into the queue, the sender
// thread takes it out and sends it to the phone. The two run at their own
// pace: the capture runs in real time, the sender runs as fast as the phone
// allows.
//
// The queue is the only place where the audio can wait on the computer, and
// audio that waits is heard late. The sender therefore keeps the queue
// short: it takes a packet out only when the phone has room for it.
//
// The code is shared by Windows and macOS. Everything that differs between
// the two systems is handed in from outside: the phone's answers, the
// margin and the time.

#include <stdint.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <vector>

#include "stream_protocol.h"

namespace audio_queue {

// How long the phone may stay quiet before the sender assumes that it is
// gone and opens the window again.
constexpr uint64_t kAckTimeoutUs = 300000;

// How long the sender may wait for the phone before it sends anyway. A
// phone that answers but does not move on would stop the sender for good,
// and a stall is better than silence: after this time the next packet goes
// out whatever the phone says, and the sender starts to wait again.
//
// The audio that waits in the queue meanwhile is dropped when it is too
// old, so the phone gets the newest audio and not the audio of the stall.
constexpr uint64_t kCreditStuckUs = 250000;

// How old the audio in the queue may be.
//
// The queue is not a buffer that empties by itself: the computer sends as
// much as the phone plays, so audio that waits in the queue waits for good
// and is heard late. When the phone falls behind for a moment, the queue
// holds the audio of that moment, and the delay of the whole stream grows
// by that much and stays there.
//
// The audio that is too old is therefore dropped instead of being sent
// late. A hole in the stream is heard as a short gap, a delay that stays
// is heard for ever.
//
// The age has to be longer than the time the sender waits for the phone in
// normal operation. The sender waits when the window is closed, and the
// window is closed whenever the phone holds a little more than the margin
// allows. A short age then drops audio that was only a moment late.
//
// The age is longer than the margin, because the sender waits at most a
// margin's worth of time for the phone: the audio in the queue then did not
// get old, it only waited for the window.
//
// The age is only a little longer than the margin. The queue is the buffer
// that keeps the stream smooth, but every millisecond in it is delay, and
// the queue never empties by itself: the audio that waits there waits for
// good. The measurements with the margin at 30 ms: an age limit of 60 ms
// had a total delay of 95 ms, 45 ms had 83 ms and 40 ms had 78 ms, and the
// dropped audio was the same in all of them. An age limit that is exactly
// the margin was 66 ms but dropped 15 blocks instead of 11, so the slack
// is not optional. The client follows the margin with a slack of 10 ms,
// so the two never drift apart.
//
// The age is shorter than the room the queue has. The audio that is too old
// is dropped first, so a phone that falls behind costs a short gap and not
// a long wait.
constexpr uint64_t kQueueMaxAgeUs = 40000;

// One packet of audio on its way to the phone.
struct Packet {
    uint32_t seq = 0;
    uint32_t frameCount = 0;
    // The moment the packet was captured, in the monotonic clock. The
    // queue uses it to tell how old the audio is.
    uint64_t captureMonoUs = 0;
    std::vector<uint8_t> payload;
};

// What the sender has to know to decide whether it may send.
struct Credit {
    // The frames the phone has received.
    //
    // Both sides count the frames that really exist. The holes the computer
    // left in the stream are not counted: the phone never heard them, and a
    // number that grows with every hole would open the window wider, so the
    // computer would send more, drop more and leave more holes.
    uint64_t receivedFrames = 0;
    // The frames that wait in the jitter buffer of the phone.
    uint64_t jitter = 0;
    // When the last acknowledgement arrived, in microseconds.
    uint64_t ackAtUs = 0;
    // The current time, in microseconds. The same clock as ackAtUs.
    uint64_t nowUs = 0;
    // The frames that may be on their way at the same time.
    uint32_t marginFrames = stream_protocol::kCreditMarginFrames;
    // How old the audio in the queue may be before it is dropped.
    uint64_t queueMaxAgeUs = audio_queue::kQueueMaxAgeUs;
};

class PacketQueue {
public:
    // Fills in what the phone told the computer. The sender waits for the
    // phone, and the phone answers while it waits, so the answer has to be
    // read again on every turn. A number that was read once would stop the
    // stream for good.
    typedef void (*CreditCallback)(void* user, Credit* credit);

    PacketQueue(CreditCallback onCredit = NULL, void* user = NULL)
        : onCredit_(onCredit), user_(user) {}

    // Puts audio into the queue.
    //
    // The queue keeps the amount of audio that waits to be sent bounded.
    // When the phone falls behind, the oldest audio is dropped: playing it
    // late would push every frame behind it later as well, while dropping
    // it keeps the stream close to the present.
    void push(Packet&& packet) {
        std::lock_guard<std::mutex> lock(mutex_);
        while (frames_ + packet.frameCount > stream_protocol::kMaxQueuedFrames &&
               !queue_.empty()) {
            const Packet& old = queue_.front();
            frames_ -= old.frameCount;
            // The dropped audio leaves a hole in the stream. The phone never
            // hears it, so it is not counted against the window: otherwise
            // the sender would count the hole as audio on its way and would
            // stop the stream for good, because the hole only grows.
            queue_.pop_front();
        }
        frames_ += packet.frameCount;
        queue_.push_back(std::move(packet));
        condition_.notify_all();
    }

    // Takes the next packet, but only when the phone has acknowledged enough
    // of the stream. That keeps the audio on its way bounded, so the delay
    // cannot grow while the stream plays.
    //
    // The acknowledgement is read inside the loop, not handed in: the phone
    // acknowledges while this thread waits, and a stale number would stop the
    // stream for good.
    bool pop(Packet& out) {
        std::unique_lock<std::mutex> lock(mutex_);
        Credit credit;
        for (;;) {
            if (stopped_) return false;
            // What the phone said the last time it answered. It is read
            // again on every turn: the phone answers while this thread
            // waits, and a number that was read once would stop the stream
            // for good.
            if (onCredit_) onCredit_(user_, &credit);
            // When the phone stops acknowledging, the window opens again
            // after a short while. A hiccup on the phone must not silence
            // the stream. The window stays bounded, so the phone is not
            // flooded with audio. A phone that has not answered yet is
            // starting up, and gets the same window: its output fills at
            // once.
            const bool stale = (credit.ackAtUs == 0) ||
                (credit.nowUs - credit.ackAtUs) > kAckTimeoutUs;
            const uint64_t now = credit.nowUs;
            // How long the sender has been waiting for the phone with a
            // closed window. The count only starts when there is audio to
            // send and the window is closed: an empty queue is not a phone
            // that does not keep up.
            const bool blockedLong = (blockedSince_ != 0) &&
                (now - blockedSince_) > kCreditStuckUs;
            // The frames that may be on their way: the ones that wait in
            // the socket and the ones that wait in the jitter buffer of the
            // phone. The audio the phone wrote to its output is not on its
            // way any more: the phone keeps that at a target of its own,
            // and the computer cannot make it shorter.
            const int64_t margin = (int64_t) credit.marginFrames;
            // The window the sender uses. A phone that is gone gets a wider
            // one, so that the stream keeps running. The age of the queue
            // bounds the rest: the audio that is too old is dropped.
            const int64_t window = stale
                ? margin + (int64_t) stream_protocol::kFailOpenFrames
                : margin;
            // The audio that is too old is dropped instead of being sent
            // late. The queue does not empty by itself, so audio that waits
            // in it waits for good and is heard late. A hole in the stream
            // is heard as a short gap, a delay that stays is heard for ever.
            const uint64_t maxAgeUs = credit.queueMaxAgeUs != 0
                ? credit.queueMaxAgeUs : kQueueMaxAgeUs;
            while (!queue_.empty() && queue_.front().captureMonoUs != 0 &&
                   credit.nowUs > queue_.front().captureMonoUs &&
                   (credit.nowUs - queue_.front().captureMonoUs) > maxAgeUs) {
                Packet& old = queue_.front();
                frames_ -= old.frameCount;
                queue_.pop_front();
            }
            if (!queue_.empty()) {
                const Packet& head = queue_.front();
                // A packet that is bigger than the window would never fit,
                // so the window is at least as big as the packet.
                const int64_t limit = (std::max)(window, (int64_t) head.frameCount);
                // The frames that are on their way when this packet goes out:
                // the ones that wait in the socket and the ones that wait in
                // the jitter buffer of the phone.
                //
                // The frames that wait in the queue of the computer are not
                // counted. They are not on their way yet, and a backlog that
                // counts against the window can never shrink: the sender
                // would wait for a phone that waits for the computer, and the
                // audio in the queue would only get older. The queue is
                // bounded by its age instead. The audio that waits too long
                // is dropped, so the delay cannot grow for good, and the
                // queue itself is never the reason the stream stops.
                //
                // The holes in the stream are not counted either. They are
                // audio that was dropped and never sent, so they are not on
                // their way. Counting them would open the window with every
                // hole, so the computer would send more, drop more and leave
                // more holes: a circle that never ends.
                const uint64_t nextSent = sentFrames_ + head.frameCount;
                // Both counters are 32 bits wide on the wire and wrap around
                // after 24.8 hours. The difference is taken on 32 bits and
                // read as a signed number, so it stays right while one has
                // wrapped around and the other has not.
                const uint32_t ahead = (uint32_t)nextSent - (uint32_t)credit.receivedFrames;
                const int64_t outstanding =
                    (int64_t)(ahead < 0x80000000u ? ahead : (int64_t)ahead - 0x100000000LL)
                    + (int64_t) credit.jitter;
                // The window is the limit of the audio that is on its way.
                // A sender that has waited long enough for a phone that does
                // not move on sends anyway: a stall is better than silence,
                // and the age of the queue keeps what goes out fresh.
                if (outstanding <= limit || blockedLong) {
                    // The count of the stall only ends when the phone really
                    // keeps up. A send that was meant to be the last one
                    // starts the count again, so the sender does not stay
                    // open for the rest of the session.
                    if (outstanding <= margin) {
                        blockedSince_ = 0;
                    } else if (blockedLong) {
                        blockedSince_ = now;
                    }
                    out = std::move(queue_.front());
                    queue_.pop_front();
                    frames_ -= out.frameCount;
                    sentFrames_ += out.frameCount;
                    return true;
                }
                // The window is closed: the phone does not keep up. The
                // count of the stall starts now. When it lasts too long, the
                // sender sends anyway.
                if (blockedSince_ == 0) blockedSince_ = now;

            }
            condition_.wait_for(lock, std::chrono::milliseconds(5));
        }
    }

    // Wakes the sender when the phone has answered. Waiting for the poll
    // would add up to five milliseconds every time the window runs out.
    //
    // The lock is taken so that an answer that arrives while the sender is
    // on its way into the wait is not lost: without it the sender would
    // sleep through the answer it is waiting for.
    void notifyCredit() {
        std::lock_guard<std::mutex> lock(mutex_);
        condition_.notify_all();
    }

    void stop() {
        std::lock_guard<std::mutex> lock(mutex_);
        stopped_ = true;
        condition_.notify_all();
    }

    void clear() {
        std::lock_guard<std::mutex> lock(mutex_);
        queue_.clear();
        frames_ = 0;
        sentFrames_ = 0;
        blockedSince_ = 0;
        // A new session needs a queue that accepts packets again.
        stopped_ = false;
    }

private:
    std::mutex mutex_;
    std::condition_variable condition_;
    std::deque<Packet> queue_;
    uint32_t frames_ = 0;
    // The frames that really went out. The phone counts the frames it
    // received, and the two numbers say how much audio is still in the
    // socket. Both count the frames that really exist, so a hole in the
    // stream does not change them.
    uint64_t sentFrames_ = 0;
    // The moment the sender started to wait for the phone.
    uint64_t blockedSince_ = 0;
    bool stopped_ = false;
    CreditCallback onCredit_;
    void* user_;
};

}  // namespace audio_queue
