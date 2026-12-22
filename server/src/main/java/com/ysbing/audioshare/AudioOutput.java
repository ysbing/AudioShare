package com.ysbing.audioshare;

import android.util.Log;

import java.io.File;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.util.zip.ZipEntry;
import java.util.zip.ZipFile;

/**
 * 基于 AAudio 的低延迟输出。
 *
 * <p>底层的库用 NDK 编译，打包在服务端包里。服务端在手机上是以一个文件的方式
 * 运行的，没有安装成应用，所以这个库要先从包里解出来，再加载。
 *
 * <p>加载失败也没关系，调用方会退回普通的 {@code AudioTrack}。
 */
final class AudioOutput implements OutputTarget {

    private static final String LIBRARY_NAME = "audioshare_audio";

    private static boolean sTried;
    private static boolean sAvailable;

    private AudioOutput() {
    }

    /**
     * 把库从服务端包里解出来并加载，整个进程只做一次。
     *
     * @param bundlePath 服务端包在手机上的路径
     * @return 加载成功返回 true
     */
    static boolean load(String bundlePath) {
        if (sTried) return sAvailable;
        sTried = true;
        if (bundlePath == null || bundlePath.isEmpty()) {
            Log.i("AudioShareAAudio", "no bundle path given");
            return false;
        }
        // 文件名带上进程号：每个服务端进程用自己的一份，后启动的不会覆盖别人正在用的文件。
        File target = new File("/data/local/tmp/lib" + LIBRARY_NAME + "-"
                + android.os.Process.myPid() + ".so");
        File temp = new File(target.getAbsolutePath() + ".part");
        try (ZipFile bundle = new ZipFile(bundlePath)) {
            // 按设备支持的 ABI 顺序找，包里有哪个就用哪个。
            for (String abi : android.os.Build.SUPPORTED_ABIS) {
                // 库在包里的路径是 lib/<abi>/lib<名字>.so。
                String wanted = "lib/" + abi + "/lib" + LIBRARY_NAME + ".so";
                ZipEntry entry = bundle.getEntry(wanted);
                if (entry == null) continue;
                try (InputStream in = bundle.getInputStream(entry);
                     FileOutputStream out = new FileOutputStream(temp)) {
                    byte[] buffer = new byte[32768];
                    int n;
                    while ((n = in.read(buffer)) > 0) {
                        out.write(buffer, 0, n);
                    }
                }
                // 先写临时文件再改名。改名是原子的，不会加载到写了一半的库。
                if (target.exists() && !target.delete()) {
                    Log.i("AudioShareAAudio", "cannot replace " + target);
                    return false;
                }
                if (!temp.renameTo(target)) {
                    Log.i("AudioShareAAudio", "cannot rename " + temp);
                    return false;
                }
                // 动态库要有可执行权限才能加载。
                target.setExecutable(true, false);
                System.load(target.getAbsolutePath());
                // 加载完文件就可以删了，库已经在内存里。删掉是为了不在 /data/local/tmp
                // 里越堆越多；服务端进程随时可能被杀掉，不能指望退出时清理。
                target.delete();
                sAvailable = true;
                Log.i("AudioShareAAudio", "library loaded from " + abi);
                return true;
            }
            Log.i("AudioShareAAudio", "no library for this device in the bundle");
        } catch (Throwable error) {
            // 任何一步失败都当作这部手机没有低延迟输出。
            Log.i("AudioShareAAudio", "library not loaded: " + error);
            sAvailable = false;
        }
        return false;
    }

    /**
     * 打开一条低延迟流。
     *
     * @return 打开的流；失败返回 null，调用方改用AudioTrack
     */
    static AudioOutput open(int sampleRate, int channels) {
        if (!sAvailable) return null;
        try {
            if (!nativeOpen(sampleRate, channels)) return null;
            AudioOutput output = new AudioOutput();
            // 旧版本的库可能没有这几个查询函数，调用会抛异常，这时整体退回AudioTrack。
            output.burstFrames = nativeBurstFrames();
            output.bufferFrames = nativeBufferFrames();
            output.fastPath = nativeIsFastPath();
            return output;
        } catch (Throwable ignored) {
            // 流已经开着了，不关掉的话它会占着手机的声音输出，AudioTrack就放不出声音。
            try {
                nativeStop();
            } catch (Throwable ignoredToo) {
            }
            return null;
        }
    }

    private boolean fastPath;
    private int burstFrames;
    private int bufferFrames;

    @Override
    public int occupancyFrames() {
        return nativeOccupancy();
    }

    @Override
    public int freeFrames() {
        return nativeFreeFrames();
    }

    @Override
    public int write(byte[] data, int offset, int length) {
        return nativeWrite(data, offset, length);
    }

    /** 设置环形缓冲区的容量（帧）。 */
    void setRingCapacity(int frames) {
        nativeSetRingCapacity(frames);
    }

    @Override
    public void start() {
        nativeStart();
    }

    @Override
    public void stop() {
        nativeStop();
    }

    /** 流已经启动。 */
    @Override
    public boolean isRunning() {
        return nativeIsRunning();
    }

    /**
     * 流是否真的在出声。
     *
     * <p>启动成功不等于在播放：系统可能把它接到了一个没人用的设备上（比如没在
     * 通话时的听筒），这时播放位置会一直停在原地。
     */
    boolean isPlaying() {
        return nativeIsPlaying();
    }

    /** 是否独占设备。只有独占才走真正的低延迟通道。 */
    boolean isFastPath() {
        return fastPath;
    }

    /** 回调一次要多少帧。 */
    int burstFrames() {
        return burstFrames;
    }

    /** 设备为这条流分配的缓冲区有多大（帧）。 */
    int bufferFrames() {
        return bufferFrames;
    }

    /**
     * 缓冲区是否足够小，值得用这条流。
     *
     * <p>有些手机会拒绝低延迟请求，改给一个很深的缓冲区。流照样报自己是低延迟
     * 模式，但音频要在里面排很久的队，这种情况下AudioTrack反而更快。
     */
    boolean isQuickBuffer() {
        if (burstFrames <= 0) return false;
        return bufferFrames > 0 && bufferFrames <= burstFrames * 4;
    }

    /** 欠载次数。 */
    @Override
    public int underruns() {
        return nativeUnderruns();
    }

    /**
     * 设备一次取走多少帧。
     *
     * <p>回调每次要的帧数是固定的，环形缓冲区至少要装得下这么多，否则会断流。
     */
    @Override
    public int pieceFrames() {
        return burstFrames;
    }

    private static native boolean nativeOpen(int sampleRate, int channels);

    private static native boolean nativeStart();

    private static native boolean nativeIsRunning();

    private static native boolean nativeIsPlaying();

    private static native int nativeWrite(byte[] data, int offset, int length);

    private static native void nativeSetRingCapacity(int frames);

    private static native int nativeOccupancy();

    private static native int nativeFreeFrames();

    private static native int nativeUnderruns();

    private static native boolean nativeIsFastPath();

    private static native int nativeBurstFrames();

    private static native int nativeBufferFrames();

    private static native void nativeStop();
}
