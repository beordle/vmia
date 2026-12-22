package org.vmia.bridgeapp;

import android.app.Instrumentation;
import android.os.Build;
import android.os.Bundle;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.security.MessageDigest;

/**
 * What `am instrument -w org.vmia.bridgeapp/.BridgeTest` runs: native methods of an arm64 library,
 * which compute and call back into Java. The results must be the same on an arm64 image and on an
 * x86-64 one with the native bridge (runtime/refactor/60-native-bridge.md, section 12, step 1).
 * Everything native runs in onCreate, on the main thread: other threads come with step 2.
 */
public final class BridgeTest extends Instrumentation {
    private final Bundle results = new Bundle();
    private long total;

    static native String sha256(byte[] data);
    native long sumThroughJava(int[] values, String name, double scale);
    static native int nest(int depth);
    static native Object[] objects(String text, Class<?> type);
    static native double mathematics(double value);
    static native int direct(ByteBuffer buffer);
    static native String catches();
    static native void throwsState(String message);
    static native String processor();
    static native long narrow(boolean z, byte b, char c, short s, int i, long j, float f, double d, boolean z2, byte b2,
                              char c2, short s2, float f2, float f3, float f4, float f5, float f6, float f7, float f8, double d2);
    static native String registered(int[][] numbers, String... words); // by RegisterNatives

    // Called by the native side.
    long add(int index, long value, float half, double scale, String name) {
        total += (long) (value * scale) + index + (long) (half * 2) + name.length();
        return total;
    }
    static int down(int depth) { return depth == 0 ? 0 : depth + nest(depth - 1); }
    static void fail(String message) { throw new IllegalArgumentException(message); }

    private void put(String key, Object value) { results.putString(key, String.valueOf(value)); }

    private static String hex(byte[] bytes) {
        StringBuilder text = new StringBuilder();
        for (byte b : bytes) text.append(String.format("%02x", b));
        return text.toString();
    }

    private void run() throws Exception {
        System.loadLibrary("bridgeapp");
        byte[] data = new byte[1 << 20];
        for (int i = 0; i < data.length; ++i) data[i] = (byte) (i * 31 + (i >> 8));
        String digest = sha256(data);
        put("sha256", digest);
        put("sha256.same", digest.equals(hex(MessageDigest.getInstance("SHA-256").digest(data))));
        put("sum", sumThroughJava(new int[] {1, -2, 300000, 4, Integer.MIN_VALUE}, "naïve 名", 1.5) + " " + total);
        put("nest", nest(30));
        Object[] made = objects("text", StringBuilder.class);
        put("objects", made.length + " " + made[0] + " " + made[1] + " " + made[2].getClass().getName());
        put("mathematics", Double.toHexString(mathematics(1.25)));
        ByteBuffer buffer = ByteBuffer.allocateDirect(64).order(ByteOrder.LITTLE_ENDIAN);
        put("direct", direct(buffer) + " " + buffer.getInt(8));
        put("catches", catches());
        try {
            throwsState("from native code");
            put("throws", "nothing");
        } catch (IllegalStateException error) {
            put("throws", error.getMessage());
        }
        put("narrow", narrow(true, (byte) -5, '\ufffe', (short) -30000, 123456789, -0x123456789abcdefL, 1.5f, -2.25, false,
                (byte) 127, '\u8001', Short.MIN_VALUE, 1, 2, 3, 4, 5, 6, 7.5f, 1e100));
        put("registered", registered(new int[][] {{1, 2}, {}, {3}}, "a", "bc"));
        put("processor", processor());
        put("os.arch", System.getProperty("os.arch"));
        put("cpu_abi", Build.CPU_ABI);
        String directory = getTargetContext().getApplicationInfo().nativeLibraryDir;
        put("directory", directory.substring(directory.lastIndexOf('/')));
        try {
            System.loadLibrary("absent");
        } catch (UnsatisfiedLinkError error) {
            put("absent", "UnsatisfiedLinkError");
        }
    }

    @Override
    public void onCreate(Bundle arguments) {
        super.onCreate(arguments);
        try {
            run();
            put("finished", true);
        } catch (Throwable error) {
            put("failed", android.util.Log.getStackTraceString(error));
        }
        start();
    }

    @Override
    public void onStart() { finish(0, results); }
}
