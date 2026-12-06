// Guest workload for tests/perf/bench.py (jit.java, jit.java-warmup): code HotSpot writes at run
// time. Each round defines new classes (hidden classes made from Template's bytecode: each one
// interpreted, then compiled anew as it gets hot) and sends objects of a growing number of classes
// through the same call site (an inline cache that HotSpot patches, and code it deoptimizes and
// compiles again as the site turns megamorphic). Prints the first round's milliseconds (the
// warm-up) and the median of the rounds after the fifth (the steady state).

import java.io.InputStream;
import java.lang.invoke.MethodHandle;
import java.lang.invoke.MethodHandles;
import java.lang.invoke.MethodType;
import java.util.Arrays;

public class Jit {
    static final int ROUNDS = 25;

    interface Shape { int value(); }
    static final class A implements Shape { public int value() { return 1; } }
    static final class B implements Shape { public int value() { return 2; } }
    static final class C implements Shape { public int value() { return 3; } }
    static final class D implements Shape { public int value() { return 4; } }
    static final class E implements Shape { public int value() { return 5; } }

    static int sum(Shape[] shapes, int n) {
        int acc = 0;
        for (int i = 0; i < n; ++i) acc += shapes[i % shapes.length].value();
        return acc;
    }

    // The bytecode each round defines again, as a new hidden class each time.
    public static final class Template {
        public static int apply(int x, int m, int c) {
            int y = x;
            for (int i = 0; i < 8; ++i) y = (y * m + c) % 1000003;
            return y;
        }
    }

    static byte[] template;

    // New code each round: 40 new classes, whose methods the compilers take up anew.
    static int round(int r) throws Throwable {
        int acc = 0;
        MethodType type = MethodType.methodType(int.class, int.class, int.class, int.class);
        for (int k = 0; k < 40; ++k) {
            Class<?> fresh = MethodHandles.lookup().defineHiddenClass(template, true).lookupClass();
            MethodHandle f = MethodHandles.lookup().findStatic(fresh, "apply", type);
            for (int i = 0; i < 3000; ++i) acc = (acc + (int) f.invokeExact(i, k + 3, r)) % 1000003;
        }
        // The call site sees one more class each round, up to all five: its inline cache changes.
        Shape[] all = {new A(), new B(), new C(), new D(), new E()};
        Shape[] shapes = Arrays.copyOf(all, 1 + r % all.length);
        acc = (acc + sum(shapes, 200000)) % 1000003;
        return acc;
    }

    public static void main(String[] args) throws Throwable {
        try (InputStream in = Jit.class.getResourceAsStream("Jit$Template.class")) {
            template = in.readAllBytes();
        }
        double[] times = new double[ROUNDS];
        int check = 0;
        for (int r = 0; r < ROUNDS; ++r) {
            long start = System.nanoTime();
            check = (check + round(r)) % 1000003;
            times[r] = (System.nanoTime() - start) / 1e6;
        }
        double[] steady = Arrays.copyOfRange(times, 5, ROUNDS);
        Arrays.sort(steady);
        System.out.printf("java-jit-warmup %.2f ms %d%n", times[0], check);
        System.out.printf("java-jit %.2f ms %d%n", steady[steady.length / 2], ROUNDS - 5);
    }
}
