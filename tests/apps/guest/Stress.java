// The Java workload of tests/apps (java.stress): a thread pool, a hot loop long enough for C2 to
// compile it (with on-stack replacement), GC pressure, and a ServerSocket with client threads on
// loopback. Prints one line whose value does not depend on scheduling.
import java.io.*;
import java.net.*;
import java.security.MessageDigest;
import java.util.*;
import java.util.concurrent.*;
import java.util.concurrent.atomic.*;

public class Stress {
    static long mix(long x, int n) {
        for (int i = 0; i < n; i++) x = x * 6364136223846793005L + 1442695040888963407L ^ (x >>> 17);
        return x;
    }

    public static void main(String[] args) throws Exception {
        long start = System.nanoTime();
        // 1. JIT: call mix until C1 and C2 have compiled it.
        long acc = 0;
        for (int i = 0; i < 20000; i++) acc ^= mix(i, 2000);

        // 2. A pool of 16 threads, 10000 tasks, contended counter.
        ExecutorService pool = Executors.newFixedThreadPool(16);
        AtomicLong sum = new AtomicLong();
        Object lock = new Object();
        long[] locked = {0};
        List<Future<?>> futures = new ArrayList<>();
        for (int t = 0; t < 10000; t++) {
            final int k = t;
            futures.add(pool.submit(() -> {
                sum.addAndGet(k);
                synchronized (lock) { locked[0]++; }
            }));
        }
        for (Future<?> f : futures) f.get();

        // 3. GC: about 2 GB allocated in short-lived arrays, some kept.
        List<byte[]> keep = new ArrayList<>();
        for (int i = 0; i < 400000; i++) {
            byte[] b = new byte[1024 + i % 8192];
            b[0] = (byte) i;
            if (i % 1000 == 0) keep.add(b);
        }
        System.gc();

        // 4. A socket server and 8 client threads, each sending 200 requests.
        byte[] body = new byte[16384];
        for (int i = 0; i < body.length; i++) body[i] = (byte) (i * 7);
        ServerSocket server = new ServerSocket(0, 64, InetAddress.getLoopbackAddress());
        Thread acceptor = new Thread(() -> {
            try {
                while (true) {
                    Socket s = server.accept();
                    pool.submit(() -> {
                        try (s; DataInputStream in = new DataInputStream(s.getInputStream());
                             OutputStream out = s.getOutputStream()) {
                            while (true) {
                                int n;
                                try { n = in.readInt(); } catch (EOFException e) { return null; }
                                out.write(body, 0, n);
                                out.flush();
                            }
                        }
                    });
                }
            } catch (IOException e) { /* closed */ }
        });
        acceptor.start();
        ExecutorService clients = Executors.newFixedThreadPool(8);
        List<Future<byte[]>> digests = new ArrayList<>();
        for (int c = 0; c < 8; c++) {
            digests.add(clients.submit(() -> {
                MessageDigest md = MessageDigest.getInstance("SHA-256");
                try (Socket s = new Socket(server.getInetAddress(), server.getLocalPort());
                     DataOutputStream out = new DataOutputStream(s.getOutputStream());
                     DataInputStream in = new DataInputStream(s.getInputStream())) {
                    byte[] buf = new byte[body.length];
                    for (int i = 0; i < 200; i++) {
                        out.writeInt(body.length);
                        out.flush();
                        in.readFully(buf);
                        md.update(buf);
                    }
                }
                return md.digest();
            }));
        }
        byte[] first = digests.get(0).get();
        for (Future<byte[]> d : digests)
            if (!Arrays.equals(d.get(), first)) throw new IllegalStateException("clients read different bytes");
        server.close();
        acceptor.join();
        clients.shutdown();
        pool.shutdown();
        pool.awaitTermination(30, TimeUnit.SECONDS);

        System.out.printf("java-stress mix=%x sum=%d locked=%d keep=%d http=%02x%02x%02x%02x%n", acc, sum.get(),
                          locked[0], keep.size(), first[0], first[1], first[2], first[3]);
        System.err.printf("java-stress: %d ms%n", (System.nanoTime() - start) / 1000000);
    }
}
