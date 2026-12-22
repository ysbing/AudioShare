package com.ysbing.audioshare;

/**
 * AudioShare 音频流的报文格式。
 *
 * <p>电脑端 client/native/stream_protocol.h 里定义着同样的常量，两端必须一致。
 *
 * <pre>
 *   格式头（16 字节）
 *     u32 magic        STREAM_MAGIC
 *     u32 sampleRate
 *     u16 channels
 *     u16 bitsPerSample
 *     u32 frameBytes   每个 PCM 帧的字节数
 *
 *   帧头（8 字节），后面跟着负载
 *     u32 seq          负载里第一个 PCM 帧的下标
 *     u32 frameCount   负载里的 PCM 帧数
 *
 *   确认（12 字节），由手机发送
 *     u32 magic        ACK_MAGIC
 *     u32 received     手机已收到的帧数
 *     u32 jitter       手机抖动缓冲区里等待的帧数
 * </pre>
 */
final class StreamProtocol {

    static final int STREAM_MAGIC = 0x43485341;
    static final int ACK_MAGIC = 0x41485343;

    static final int FORMAT_HEADER_BYTES = 16;
    static final int FRAME_HEADER_BYTES = 8;
    static final int ACK_BYTES = 12;

    private StreamProtocol() {
    }
}
