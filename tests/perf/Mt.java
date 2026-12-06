// Guest workload for tests/perf/bench.py (mt.java, mt.java-warmup): four threads of one JVM run
// code at once. Each round, a pool of four threads runs the same mix of library code (formatting,
// regular expressions, big numbers, collections, streams and lambdas), each with its own data: the
// first round finds all of it new (the interpreter's code, then the compilers' as it gets hot,
// needed by four threads together), the later ones run what the compilers made. Prints the first
// round's milliseconds (the warm-up) and the median of the rounds after the second (the steady
// state).

import java.math.BigInteger;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.Map;
import java.util.TreeMap;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.Future;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import java.util.stream.Collectors;
import java.util.stream.IntStream;

public class Mt {
    static final int THREADS = 4;
    static final int ROUNDS = 6;
    static final Pattern WORD = Pattern.compile("([a-z]+)-(\\d+)");

    static long work(int seed) {
        long acc = seed;
        StringBuilder text = new StringBuilder();
        for (int i = 0; i < 2000; ++i) text.append(String.format("%s-%d ", Integer.toString(i * 31 + seed, 36), i));
        Matcher m = WORD.matcher(text);
        while (m.find()) acc += m.group(1).length() + Integer.parseInt(m.group(2));
        BigInteger big = BigInteger.valueOf(seed + 3);
        for (int i = 0; i < 300; ++i) big = big.multiply(BigInteger.valueOf(i + 7)).mod(BigInteger.ONE.shiftLeft(521).subtract(BigInteger.ONE));
        acc += big.bitCount();
        Map<String, Integer> counts = new TreeMap<>();
        for (int i = 0; i < 20000; ++i) counts.merge("k" + ((i * 7 + seed) % 997), 1, Integer::sum);
        acc += counts.size();
        List<Integer> list = IntStream.range(0, 50000).map(i -> (i * 2654435761L + seed) % 100003 > 0 ? i : -i)
                .boxed().collect(Collectors.toCollection(ArrayList::new));
        acc += list.stream().filter(x -> x % 3 == 0).mapToLong(x -> x).sum();
        int[] numbers = list.stream().mapToInt(Integer::intValue).toArray();
        Arrays.sort(numbers);
        acc += numbers[numbers.length / 2];
        return acc;
    }

    public static void main(String[] args) throws Exception {
        ExecutorService pool = Executors.newFixedThreadPool(THREADS);
        long[] times = new long[ROUNDS];
        long check = 0;
        for (int r = 0; r < ROUNDS; ++r) {
            long start = System.nanoTime();
            List<Future<Long>> results = new ArrayList<>();
            for (int t = 0; t < THREADS; ++t) {
                final int seed = r * THREADS + t;
                results.add(pool.submit(() -> work(seed)));
            }
            for (Future<Long> f : results) check += f.get();
            times[r] = System.nanoTime() - start;
        }
        pool.shutdown();
        long[] steady = Arrays.copyOfRange(times, 2, ROUNDS);
        Arrays.sort(steady);
        System.out.printf("java-mt-warmup %.2f%n", times[0] / 1e6);
        System.out.printf("java-mt %.2f%n", steady[steady.length / 2] / 1e6);
        System.out.println("check " + check);
    }
}
