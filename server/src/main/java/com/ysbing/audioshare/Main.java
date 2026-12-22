package com.ysbing.audioshare;

import android.media.AudioFormat;
import android.media.AudioTrack;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;

import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.util.ArrayDeque;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicLong;

/**
 * AudioShare 流的手机端。
 *
 * <p>电脑发来的帧都带着自己在流里的位置。手机把在路上的音频放进一个小的抖动
 * 缓冲区，再按输出播放的速度写给输出。
 *
 * <p>输出是 {@link AudioTrack}，在手机允许时用 AAudio 的低延迟流。输出里存
 * 多少音频由写入方决定，不由输出的大小决定：写入方把它填到一个目标量就停。
 */
public class Main {

    // 缓冲区音频
    private static final int SOCKET_AUDIO_BUFFER_BYTES = 16 * 1024;

    public static void main(String[] args) {
        try {
            Options options = Options.parse(args);
            try (LocalSocket socket = connect(options.socketName, options.connectCode)) {
                InputStream inputStream = socket.getInputStream();
                OutputStream outputStream = socket.getOutputStream();

                // 决定用什么格式打开
                byte[] header = readFully(inputStream, StreamProtocol.FORMAT_HEADER_BYTES);
                if (readInt32LE(header, 0) != StreamProtocol.STREAM_MAGIC) {
                    throw new IOException("BAD_FORMAT_HEADER");
                }
                int sampleRate = readInt32LE(header, 4);
                int channels = readInt16LE(header, 8);
                int bits = readInt16LE(header, 10);
                int frameBytes = readInt32LE(header, 12);
                if (bits != 16) throw new IOException("UNSUPPORTED_BITS");
                if (frameBytes <= 0) throw new IOException("BAD_FRAME_SIZE");
                // 每帧的字节数必须等于 声道数 × 2，否则后面的读写都会错位。
                if (frameBytes != channels * (bits / 8)) {
                    throw new IOException("BAD_FRAME_SIZE");
                }

                play(inputStream, outputStream, sampleRate, channels, frameBytes, options);
            }
        } catch (Exception e) {
            e.printStackTrace();
        }
    }

    private static LocalSocket connect(String abstractName, String connectCode) throws IOException {
        LocalSocket localSocket = new LocalSocket();
        localSocket.connect(new LocalSocketAddress(abstractName));
        try {
            localSocket.setReceiveBufferSize(SOCKET_AUDIO_BUFFER_BYTES);
        } catch (IOException ignored) {
            // 设置接收缓冲区失败不影响使用，不能因此中断连接。
        }
        OutputStream outputStream = localSocket.getOutputStream();
        // 先发连接码，以换行结束。这之后手机发给电脑的就都是确认包了。
        outputStream.write((connectCode + "\n").getBytes());
        outputStream.flush();
        return localSocket;
    }

    private static byte[] readFully(InputStream in, int len) throws IOException {
        byte[] buf = new byte[len];
        readFully(in, buf, len);
        return buf;
    }

    private static void readFully(InputStream in, byte[] buf, int len) throws IOException {
        int offset = 0;
        while (offset < len) {
            int n = in.read(buf, offset, len - offset);
            if (n == -1) throw new IOException("STREAM_INCOMPLETE");
            offset += n;
        }
    }

    private static int readInt32LE(byte[] buf, int offset) {
        return (buf[offset] & 0xFF)
                | ((buf[offset + 1] & 0xFF) << 8)
                | ((buf[offset + 2] & 0xFF) << 16)
                | ((buf[offset + 3] & 0xFF) << 24);
    }

    private static int readInt16LE(byte[] buf, int offset) {
        return (buf[offset] & 0xFF) | ((buf[offset + 1] & 0xFF) << 8);
    }

    private static void putInt32LE(byte[] buf, int offset, int value) {
        buf[offset] = (byte) (value & 0xFF);
        buf[offset + 1] = (byte) ((value >> 8) & 0xFF);
        buf[offset + 2] = (byte) ((value >> 16) & 0xFF);
        buf[offset + 3] = (byte) ((value >> 24) & 0xFF);
    }

    /**
     * 一个数据包：音频数据加上它在流里的位置。
     *
     * <p>seq 是这包第一帧的帧号，offsetFrames 记录这包已经被取走了多少帧。
     */
    private static final class Packet {
        byte[] data;
        int frames;
        long seq;
        int offsetFrames;
    }

    /**
     * 抖动缓冲区：已经收到、还没写给输出的音频，按到达顺序排成队列。
     *
     * <p>积压超过上限时丢最旧的。旧音频已经晚了，留着只会让后面每一帧也跟着
     * 晚，所以宁可丢掉。
     */
    private static final class JitterBuffer {
        private final ArrayDeque<Packet> packets = new ArrayDeque<>();
        private final int frameBytes;
        private final long limitFrames;
        private long frames;
        private long dataVersion;
        private boolean gapPending;

        JitterBuffer(int frameBytes, long limitFrames) {
            this.frameBytes = frameBytes;
            this.limitFrames = limitFrames;
        }

        synchronized void add(Packet packet) {
            packets.addLast(packet);
            frames += packet.frames;
        }

        /**
         * 把积压压回上限以内。
         *
         * @return 丢掉了多少帧
         */
        synchronized long trim() {
            long dropped = 0;
            while (frames > limitFrames && !packets.isEmpty()) {
                Packet head = packets.peekFirst();
                dropped += head.frames - head.offsetFrames;
                frames -= head.frames - head.offsetFrames;
                packets.pollFirst();
                gapPending = true;
            }
            return dropped;
        }

        /**
         * 从队首取音频，最多取 {@code maxFrames} 帧。
         *
         * <p>一次只取同一个包里的帧，这样取出来的帧在流里一定是连续的。包里如果
         * 夹着丢帧留下的空洞，写进去时位置就错了。
         *
         * @param out 取出的数据放这里，至少 {@code maxFrames * frameBytes} 字节
         * @param streamStart 返回取出的第一帧的帧号
         * @param gapOut 返回这次取出之前有没有丢过音频。标志在这里一并清掉，
         *               所以取出期间发生的丢弃也漏不掉。
         * @return 实际取出的帧数
         */
        synchronized int take(byte[] out, int maxFrames, long[] streamStart,
                boolean[] gapOut) {
            Packet head = packets.peekFirst();
            if (gapOut != null) gapOut[0] = false;
            if (head == null || maxFrames <= 0) return 0;
            int available = head.frames - head.offsetFrames;
            int take = Math.min(available, maxFrames);
            System.arraycopy(head.data, head.offsetFrames * frameBytes, out, 0,
                    take * frameBytes);
            if (streamStart != null) {
                streamStart[0] = head.seq + head.offsetFrames;
            }
            head.offsetFrames += take;
            frames -= take;
            if (head.offsetFrames >= head.frames) packets.pollFirst();
            if (gapOut != null && gapPending) {
                gapOut[0] = true;
                gapPending = false;
            }
            return take;
        }

        /** 每收到一个包就加一，用来判断等待期间有没有新数据到达。 */
        synchronized long version() {
            return dataVersion;
        }

        /** 队首那一帧的帧号，缓冲区为空时返回 -1。 */
        synchronized long nextStreamPos() {
            Packet head = packets.peekFirst();
            if (head == null) return -1;
            return head.seq + head.offsetFrames;
        }

        /** 缓冲区里积压的帧数。 */
        synchronized long frames() {
            return frames;
        }

        /**
         * 等新数据到达，最多等 {@code timeoutMs} 毫秒。
         *
         * @param since 调用方上次看到的版本号。版本号已经变了就不等，直接返回。
         */
        synchronized void waitForData(long since, long timeoutMs)
                throws InterruptedException {
            if (dataVersion == since) wait(timeoutMs);
        }

        synchronized void notifyData() {
            dataVersion++;
            notifyAll();
        }
    }

    private static void play(InputStream inputStream, OutputStream ackStream, int sampleRate,
                             int channels, int frameBytes, Options options) throws IOException {
        int channelMask = (channels == 1)
                ? AudioFormat.CHANNEL_OUT_MONO
                : AudioFormat.CHANNEL_OUT_STEREO;

        int minBuffer = AudioTrack.getMinBufferSize(sampleRate, channelMask,
                AudioFormat.ENCODING_PCM_16BIT);
        if (minBuffer <= 0) {
            // 系统给不出最小缓冲区（格式不支持）时用 4 KB 兜底。
            minBuffer = 4096;
        }
        // 音轨缓冲区只要够用就行。真正决定延迟的是里面积压了多少音频，由写入线程控制。
        int trackBuffer = minBuffer * 2;

        // 写入线程要把输出里的积压保持在 targetFrames 左右（不是音轨缓冲区的大小）。
        //
        // 这部分积压就是手机这一侧自己加的延迟：每多 1 毫秒，每一帧都要多等
        // 1 毫秒才能播出来，所以要尽量小。抖动缓冲区里的音频则是在网络短暂
        // 没数据时的补给，不算在这里。
        int targetMs = 12;
        int targetFrames = Math.max(1, (int) Math.round(targetMs * (sampleRate / 1000.0)));

        // 抖动缓冲区的积压上限。超过就丢最旧的，保证延迟不会越拖越大。
        int pendingMs = 60;
        long pendingLimitFrames = Math.max(targetFrames,
                (int) Math.round(pendingMs * (sampleRate / 1000.0)));

        // 优先用 AAudio 低延迟流，延迟比 AudioTrack 小得多。以下情况退回
        // AudioTrack：库没加载上、流没抢到独占设备、缓冲区太深、流其实没在出声。
        // 无论用哪个，声音都能播出来。
        OutputTarget chosen = null;
        final AudioOutput lowLatency = AudioOutput.load(options.bundlePath)
                ? AudioOutput.open(sampleRate, channels) : null;
        if (lowLatency != null) {
            if (!lowLatency.isFastPath()) {
                // 流没抢到独占设备，要让位。先关掉它再开 AudioTrack，否则手机的声音输出会被它占着。
                lowLatency.stop();
            } else if (!lowLatency.isQuickBuffer()) {
                // 设备没给低延迟缓冲区，而是给了一个很深的。流虽然报的是低延迟
                // 模式，音频却要在里面排很久的队，这种情况下 AudioTrack 反而更快。
                errorLog("the low latency stream has a deep buffer: "
                        + lowLatency.bufferFrames() + " frames");
                lowLatency.stop();
            } else {
                // 回调一次要 burstFrames 帧（一次“突发”）。
                final int burstFrames = lowLatency.burstFrames();
                // 设备缓冲区里排队的音频看不到，只能估：缓冲区总大小减去回调刚
                // 取走的那一个突发，剩下的都还在排队。
                final int deviceFrames = Math.max(0,
                        lowLatency.bufferFrames() - burstFrames);
                // 环形缓冲区里多留几个突发，是为了某次写入晚到时不断流；但每多留
                // 一个突发就多一份延迟，所以只留两个。
                int ringFrames = Math.max(1, burstFrames * 2);
                // 写入线程要保持的积压 = 设备里排队的 + 环形缓冲区里的。
                // AudioTrack 不需要这样拆开，它的播放位置已经包含了所有写入的音频。
                targetFrames = deviceFrames + ringFrames;
                pendingLimitFrames = Math.max(targetFrames, pendingLimitFrames);
                // 环形缓冲区只留这么大：超出的旧音频会自动被挤掉，不会越积越多。
                lowLatency.setRingCapacity(ringFrames);
                // 启动流，然后确认它真的在出声。
                try {
                    lowLatency.start();
                } catch (Throwable ignored) {
                }
                if (lowLatency.isRunning() && lowLatency.isPlaying()) {
                    chosen = lowLatency;
                } else {
                    // 流启动成功但没有真的在播（比如被接到了没人用的设备上）。
                    // 改用 AudioTrack，它总能出声。
                    errorLog("the low latency stream did not start");
                    lowLatency.stop();
                }
            }
        }
        if (chosen == null) {
            try {
                chosen = new AudioTrackOutput(sampleRate, channelMask, trackBuffer, frameBytes);
            } catch (Throwable error) {
                // 没有可用的输出就没有声音，但服务端不该因此把整个客户端拖垮，所以记一条错误后正常退出。
                errorLog("no output: " + error);
                throw new IOException("NO_OUTPUT");
            }
            // 积压目标不能超过音轨缓冲区的容量，要给单次写入留出余量。
            targetFrames = Math.min(targetFrames, Math.max(1, trackBuffer / frameBytes - 2));
        }
        final OutputTarget output = chosen;
        output.start();

        final JitterBuffer jitter = new JitterBuffer(frameBytes, pendingLimitFrames);
        // 手机累计收到的帧数。电脑也记着自己发了多少，两者相减就是还堵在套接字
        // 里的音频。只统计真实存在的帧，所以丢帧不影响这个数。
        final AtomicLong receivedFrames = new AtomicLong();
        final int fadeFrames = Math.max(1, (int) Math.round(3.0 * sampleRate / 1000.0));
        final int writeTargetFrames = targetFrames;
        // 设备第一次取数之前，还不知道它一次取多少。音轨里存的比它一次取的还少
        // 就会断流，而只有存够了才看得出它取了多少。所以第一次先多填一些，
        // 等设备取过第一次、量出块大小后再降到目标量。
        // 普通音轨要写满整个缓冲区设备才开始取数：只填一半时播放头一直不动，
        // 写入线程就再也不写了（小米 96 kHz 实测）。低延迟输出保持原来的量。
        final int firstFillFrames = Math.max(targetFrames, (chosen instanceof AudioTrackOutput)
                ? trackBuffer / frameBytes
                : minBuffer / frameBytes / 2);

        // 读取线程结束时会置位，写入线程看到就退出，这样不会在写入途中关掉输出。
        final AtomicBoolean readerDone = new AtomicBoolean(false);
        final Thread reader = new Thread(new Runnable() {
            @Override
            public void run() {
                try {
                    readLoop(inputStream, jitter, receivedFrames, frameBytes);
                } finally {
                    readerDone.set(true);
                }
            }
        }, "audioshare-reader");
        reader.setPriority(Thread.MAX_PRIORITY);

        final Thread writer = new Thread(new Runnable() {
            @Override
            public void run() {
                writeLoop(output, jitter, ackStream, receivedFrames, readerDone,
                        writeTargetFrames, firstFillFrames, frameBytes, fadeFrames);
            }
        }, "audioshare-writer");
        writer.setPriority(Thread.MAX_PRIORITY);
        // 两个线程都设为守护线程：主线程一结束服务端就退出。残留的服务端进程
        // 会一直占着手机的声音输出。
        reader.setDaemon(true);
        writer.setDaemon(true);

        writer.start();
        reader.start();
        try {
            // 读到流结束（readerDone）或写入线程退出（输出坏了）时结束会话。
            //
            // 只等读取线程不行：写入线程停了之后，电脑还在发数据，读取线程会一直
            // 阻塞在读套接字上，输出就关不掉，手机上别的应用也放不了声音。
            while (true) {
                if (readerDone.get()) break;
                if (!writer.isAlive()) {
                    errorLog("the writer stopped, the stream ends");
                    break;
                }
                Thread.sleep(50);
            }
        } catch (InterruptedException ignored) {
        }
        // 关输出之前必须先让写入线程退出，否则它会在输出释放后继续写。
        writer.interrupt();
        try {
            writer.join(2000);
        } catch (InterruptedException ignored) {
        }
        if (writer.isAlive()) {
            // 写入线程没停下来，就不释放输出：往已释放的 AudioTrack 里写会让
            // 手机崩溃；让它泄漏最多是占着声音输出到进程结束。
            errorLog("the writer did not stop, the output is not released");
            return;
        }
        output.stop();
    }

    /**
     * 从套接字读取音频包，放进抖动缓冲区。
     */
    private static void readLoop(InputStream inputStream, JitterBuffer jitter,
            AtomicLong receivedFrames, int frameBytes) {
        android.os.Process.setThreadPriority(android.os.Process.THREAD_PRIORITY_URGENT_AUDIO);
        byte[] header = new byte[StreamProtocol.FRAME_HEADER_BYTES];
        long lastSeq = 0;
        try {
            while (!Thread.currentThread().isInterrupted()) {
                readFully(inputStream, header, header.length);
                long seq = readInt32LE(header, 0) & 0xFFFFFFFFL;
                // 帧号在协议里是 32 位的，2^32 帧（约 25 小时）后会回绕。这里把它
                // 扩展成 64 位，让帧号一直递增。
                //
                // 回绕要和上一次扩展后的帧号比。只和它的低 32 位比的话，第一次
                // 回绕之后帧号会被错误地减回去。
                long extended = (lastSeq & ~0xFFFFFFFFL) + seq;
                if (extended < lastSeq) extended += 0x100000000L;
                seq = extended;
                lastSeq = seq;
                int frameCount = readInt32LE(header, 4);
                if (frameCount < 0 || frameCount > 48000) throw new IOException("BAD_FRAME_COUNT");
                byte[] payload = new byte[frameCount * frameBytes];
                readFully(inputStream, payload, payload.length);

                Packet packet = new Packet();
                packet.data = payload;
                packet.frames = frameCount;
                packet.seq = seq;
                jitter.add(packet);
                jitter.trim();
                // 累计收到的帧数，电脑靠它估算套接字里还堵着多少音频。
                receivedFrames.addAndGet(frameCount);

                jitter.notifyData();
            }
        } catch (IOException ignored) {
            // 读不到数据了：流结束或连接断开。
        }
    }

    /**
     * 把音频按输出播放的速度写给输出。
     *
     * <p>输出里始终只保持目标量的积压：少了会断流，多了延迟就上去了。多出来的
     * 音频由读取线程从抖动缓冲区里丢掉，所以延迟不会越拖越大。
     */
    private static void writeLoop(OutputTarget output, JitterBuffer jitter,
            OutputStream ackStream, AtomicLong receivedFrames, AtomicBoolean readerDone,
            int targetFrames, int firstFillFrames,
            int frameBytes, int fadeFrames) {
        android.os.Process.setThreadPriority(android.os.Process.THREAD_PRIORITY_AUDIO);

        byte[] buffer = new byte[Math.max(firstFillFrames, 480) * frameBytes];
        final long[] streamStart = new long[1];
        final boolean[] gapFlag = new boolean[1];
        long writtenFrames = 0;
        // 上一次写入的结束帧号。用来判断下一次写入前面有没有空洞。
        long lastWriteEnd = -1;
        long lastAckMs = 0;
        int emptyWrites = 0;
        // 上次看到的欠载次数。
        int lastUnderruns = 0;
        // 上次写入以来输出有没有欠载过。
        boolean ranDry = false;

        try {
            long version = 0;
            boolean progressed = false;
            long lastLivenessMs = 0;
            while (!Thread.currentThread().isInterrupted() && !readerDone.get()) {
                progressed = false;
                // 先记下当前版本号。写入期间如果来了新数据，下次循环不会漏掉。
                version = jitter.version();
                // 每 500 毫秒检查一次输出是否还活着。输出坏了以后写入线程会对着
                // 一个永远满的缓冲区空转。
                long nowMs = System.currentTimeMillis();
                if (nowMs - lastLivenessMs >= 500) {
                    lastLivenessMs = nowMs;
                    if (!output.isRunning()) {
                        errorLog("the output is not running any more");
                        break;
                    }
                }
                int occupancy = output.occupancyFrames();
                // 欠载时输出播的是静音。静音之前的那段音频写进去时没做淡出，现在
                // 已经在输出里了，没法补。记下来，让下一段音频淡入，声音回来时
                // 就不会爆音。欠载不会在流里留下空洞，没有别的办法发现它。
                int underruns = output.underruns();
                if (underruns > lastUnderruns) ranDry = true;
                lastUnderruns = underruns;
                // 设备一次取走 piece 帧。积压比这还少的话，两次取数之间就会断流，
                // 所以不管配置的目标量多小，都不能低于一个 piece。
                int piece = output.pieceFrames();
                int target = piece > 0 ? Math.max(targetFrames, piece) : firstFillFrames;
                int want = target - occupancy;
                // 实际能写多少：既不能超过目标量，也不能超过输出的剩余空间。
                int room = want > 0 ? Math.min(want, output.freeFrames()) : 0;

                if (room > 0) {
                    version = jitter.version();
                    int take = jitter.take(buffer, Math.min(room, buffer.length / frameBytes),
                            streamStart, gapFlag);
                    if (take > 0) {
                        // 前面有空洞的话，音频是突然从静音跳到有声的，会爆音，所以
                        // 开头要淡入。空洞有两种来源：手机这边缓冲区满了自己丢的，
                        // 和电脑那边跟不上丢的（帧号接不上）。会话的第一次写入
                        // 前面也按静音处理。
                        boolean holeBefore = lastWriteEnd >= 0 && streamStart[0] != lastWriteEnd;
                        boolean fadeIn = gapFlag[0] || holeBefore || lastWriteEnd < 0 || ranDry;
                        // 这次写入后面如果紧跟着一次丢弃，结尾也要淡出。
                        //
                        // 但“后面缓冲区空了”不等于有空洞：下一个包可能正好接上。
                        // 这时淡出会让每个包结尾都掉一下音量。所以只在后面确实排着
                        // 别的包、而且它的帧号接不上时，才做淡出；接不上的情况留给
                        // 下一次写入淡入。
                        long next = jitter.nextStreamPos();
                        boolean holeAfter = next >= 0 && next != streamStart[0] + take;
                        applyFades(buffer, take * frameBytes, frameBytes, fadeIn, holeAfter, fadeFrames);
                        int written = output.write(buffer, 0, take * frameBytes);
                        if (written < 0) break;
                        // 连续 20 次一个字节都写不进去，说明输出已经坏了，再等也没用。
                        if (written == 0) {
                            if (++emptyWrites >= 20) {
                                errorLog("the output takes no audio");
                                break;
                            }
                        } else {
                            emptyWrites = 0;
                        }
                        int writtenFramesNow = written / frameBytes;
                        writtenFrames += writtenFramesNow;
                        lastWriteEnd = streamStart[0] + writtenFramesNow;
                        ranDry = false;
                        progressed = writtenFramesNow > 0;
                    }
                }

                if (nowMs - lastAckMs >= 2) {
                    lastAckMs = nowMs;
                    // 每 2 毫秒向电脑汇报一次，电脑据此决定还能发多少。
                    //
                    // 汇报两个数。第一个是手机累计收到的帧数：电脑拿它和自己发出的
                    // 帧数一减，就知道还有多少音频堵在套接字里。第二个是抖动缓冲区
                    // 里的积压：电脑要控制它，因为它直接变成延迟。
                    //
                    // 两个数都只算真实存在的帧。电脑丢掉的帧不算进去：手机根本没
                    // 收到，如果算进去，额度会越放越宽，电脑就会发得更多、丢得
                    // 更多，形成恶性循环。
                    long jitterFrames = Math.max(0, jitter.frames());
                    if (!sendAck(ackStream, receivedFrames.get(), jitterFrames)) {
                        break;
                    }
                }

                try {
                    // 这次循环写进了东西就立刻再转一圈，不睡。什么都没写成
                    // （缓冲区空了，或者输出满了）才等一会儿，避免空转。
                    if (!progressed) {
                        jitter.waitForData(version, 2);
                    }
                } catch (InterruptedException ignored) {
                    break;
                }
            }
        } catch (Throwable error) {
            // 输出异常。写入线程就此结束，但服务端还要把错误报出去再退出。
            errorLog("writer stopped: " + error);
        }
    }

    /**
     * 向电脑汇报手机这边的接收情况。
     *
     * <p>电脑收到后才继续发下一个包，所以在路上的音频不会攒多。
     *
     * @param receivedFrames 手机累计收到的帧数
     * @param jitter         抖动缓冲区里积压的帧数
     */
    private static boolean sendAck(OutputStream ackStream, long receivedFrames,
                                long jitter) {
        byte[] ack = new byte[StreamProtocol.ACK_BYTES];
        putInt32LE(ack, 0, StreamProtocol.ACK_MAGIC);
        putInt32LE(ack, 4, (int) (receivedFrames & 0xFFFFFFFFL));
        putInt32LE(ack, 8, (int) (Math.max(0, jitter) & 0xFFFFFFFFL));
        try {
            ackStream.write(ack);
            ackStream.flush();
        } catch (IOException gone) {
            // 写确认包失败，说明电脑已经断开了。服务端必须退出：残留的进程会占着
            // 手机的声音输出和 adb 连接，而且每残留一个，下一次连接就更慢。
            return false;
        }
        return true;
    }

    /**
     * 给一段音频的开头和结尾做淡入淡出，避免和相邻的静音之间出现爆音。
     *
     * @param fadeIn  前面是静音，开头要淡入
     * @param fadeOut 后面是静音，结尾要淡出
     */
    private static void applyFades(byte[] buffer, int byteCount, int frameBytes,
            boolean fadeIn, boolean fadeOut, int fadeFrames) {
        int frames = byteCount / frameBytes;
        int channels = Math.max(1, frameBytes / 2);
        if (fadeIn) {
            int n = Math.min(fadeFrames, frames);
            for (int i = 0; i < n; i++) {
                // 只有一帧时没有渐变可做（会除以 0），保持原样。
                float gain = n > 1 ? i / (float) (n - 1) : 1.0f;
                scaleFrame(buffer, i * frameBytes, gain, channels);
            }
        }
        if (fadeOut) {
            int n = Math.min(fadeFrames, frames);
            for (int i = 0; i < n; i++) {
                int frame = frames - n + i;
                float gain = n > 1 ? (n - 1 - i) / (float) (n - 1) : 1.0f;
                scaleFrame(buffer, frame * frameBytes, gain, channels);
            }
        }
    }

    /** 把一帧里每个声道的采样都乘以增益。 */
    private static void scaleFrame(byte[] buffer, int offset, float gain, int channels) {
        for (int c = 0; c < channels; c++) {
            int sample = offset + c * 2;
            // 采样是有符号的 16 位数，必须先转成 short 再放大。如果按无符号数
            // 处理，波形的负半周会变成很大的正数，听起来就是爆音。
            int value = (short) ((buffer[sample] & 0xFF)
                    | ((buffer[sample + 1] & 0xFF) << 8));
            int scaled = (int) (value * gain);
            if (scaled > 32767) scaled = 32767;
            if (scaled < -32768) scaled = -32768;
            buffer[sample] = (byte) (scaled & 0xFF);
            buffer[sample + 1] = (byte) ((scaled >> 8) & 0xFF);
        }
    }

    /** 报告播放期间出现的问题，写进手机系统日志。 */
    private static void errorLog(String line) {
        try {
            android.util.Log.e("AudioShare", line);
        } catch (Throwable ignored) {
            // 写日志失败不能影响播放。
        }
    }
}
