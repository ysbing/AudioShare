package com.ysbing.audioshare;

/**
 * 声音输出的统一接口。
 *
 * <p>手机上有两种输出可以用：普通的 {@code AudioTrack}，和 AAudio 的低延迟流。
 * 写入线程只面向这个接口，具体用哪种在启动时决定。
 */
interface OutputTarget {

    /**
     * 输出里积压了多少帧（还没播出去的）。
     *
     * <p>这就是手机这一侧自己造成的延迟，越少声音越跟得上。
     */
    int occupancyFrames();

    /**
     * 还能再写多少帧。
     *
     * <p>写入线程先问再写，保证每次都写得进去，不会在半路丢数据。
     */
    int freeFrames();

    /** 写入音频。返回实际写入的字节数，出错返回 -1。 */
    int write(byte[] data, int offset, int length);

    void start();

    void stop();

    /**
     * 输出是否还活着。
     *
     * <p>输出坏掉后写入线程会一直等空间，等不到，所以要定期检查。
     */
    boolean isRunning();

    /**
     * 欠载次数（该播的时候没数据，播成了静音）。
     *
     * <p>积压得越少延迟越低，但太少了容易欠载。测量时看这个数，判断目标量
     * 是不是还能再降。
     */
    int underruns();

    /**
     * 设备一次取走多少帧。
     *
     * <p>设备不是一帧一帧取的，而是固定大小一块一块取。输出里存得不足一块时，
     * 两次取数之间会断流。所以写入线程保证积压不少于一块。0 表示还没测出来。
     */
    int pieceFrames();
}
