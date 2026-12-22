package com.ysbing.audioshare;

import android.media.AudioAttributes;
import android.media.AudioFormat;
import android.media.AudioTrack;
import android.os.Build;

/**
 * 基于 AudioTrack 的普通输出，所有手机都能用。
 *
 * <p>AudioTrack 按写入顺序播放。延迟取决于音轨里积压了多少音频，所以写入线程
 * 只把音轨填到目标量，不让它填满。
 */
final class AudioTrackOutput implements OutputTarget {

    private final AudioTrack track;
    private final int bytesPerFrame;
    private final int bufferFrames;
    // 估计设备取数粒度时允许的最大值：超过 100 毫秒的跳变一律当作卡顿。
    private final int maxPieceFrames;
    private long writtenFrames;
    private long lastHead = -1;
    // 上次查询时音轨里积压的帧数，用来判断一次跳变是否合理。
    private int lastOccupancy;
    private int pieceFrames;

    AudioTrackOutput(int sampleRate, int channelMask, int bufferBytes, int bytesPerFrame) {
        this.bytesPerFrame = bytesPerFrame;
        this.bufferFrames = Math.max(1, bufferBytes / Math.max(1, bytesPerFrame));
        this.maxPieceFrames = Math.max(1, sampleRate / 10);
        AudioTrack.Builder builder = new AudioTrack.Builder()
                .setAudioAttributes(new AudioAttributes.Builder()
                        .setUsage(AudioAttributes.USAGE_MEDIA)
                        .setContentType(AudioAttributes.CONTENT_TYPE_MUSIC)
                        .build())
                .setAudioFormat(new AudioFormat.Builder()
                        .setEncoding(AudioFormat.ENCODING_PCM_16BIT)
                        .setSampleRate(sampleRate)
                        .setChannelMask(channelMask)
                        .build())
                .setBufferSizeInBytes(bufferBytes)
                .setTransferMode(AudioTrack.MODE_STREAM);
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            builder.setPerformanceMode(AudioTrack.PERFORMANCE_MODE_LOW_LATENCY);
        }
        track = builder.build();
        // 设备不接受这个格式时音轨创建失败。失败的音轨写不进去也播不了，直接放弃。
        if (track.getState() != AudioTrack.STATE_INITIALIZED) {
            track.release();
            throw new IllegalStateException("track not initialized");
        }
    }

    @Override
    public int occupancyFrames() {
        int head = track.getPlaybackHeadPosition();
        if (lastHead >= 0) {
            // 设备是成块取音频的：每取走一块，播放位置就往前跳一段，跳的幅度
            // 就是一块的大小。音轨里存的比一块还少时，两次取数之间会断流，播成静音。
            long delta = ((long) head - (lastHead & 0xFFFFFFFFL)) & 0xFFFFFFFFL;
            // 只有音轨里确实存了那么多，跳变才是一块的大小。跳得比存过的还多，
            // 说明中间断流过（播放位置把那段静音也算了进去），不能当成块大小，
            // 否则以后每次都多存一块，声音就永久变晚了。超过 100 毫秒的跳变
            // 同样不算，那是卡顿。
            if (delta > pieceFrames && delta <= maxPieceFrames
                    && lastOccupancy >= delta) {
                pieceFrames = (int) delta;
            }
        }
        lastHead = head;
        long waiting = writtenFrames - (head & 0xFFFFFFFFL);
        if (waiting < 0) {
            // 播放位置是 32 位的，播满 2^32 帧会回绕。回绕前写入的音频早就播完了。
            waiting += 0x100000000L;
        }
        lastOccupancy = (int) waiting;
        return (int) waiting;
    }

    @Override
    public int pieceFrames() {
        return pieceFrames;
    }

    @Override
    public int freeFrames() {
        int free = bufferFrames - occupancyFrames();
        return free > 0 ? free : 0;
    }

    @Override
    public int write(byte[] data, int offset, int length) {
        int written = track.write(data, offset, length);
        if (written > 0) {
            writtenFrames += written / bytesPerFrame;
        }
        return written;
    }

    @Override
    public void start() {
        track.play();
    }

    @Override
    public boolean isRunning() {
        // 停止或丢失设备的音轨不能用了。状态值本身说明不了问题（释放后的音轨
        // 状态不变），所以播放状态也要一起看。
        return track.getState() == AudioTrack.STATE_INITIALIZED
                && track.getPlayState() == AudioTrack.PLAYSTATE_PLAYING;
    }

    @Override
    public int underruns() {
        return track.getUnderrunCount();
    }

    @Override
    public void stop() {
        track.stop();
        track.release();
    }
}
