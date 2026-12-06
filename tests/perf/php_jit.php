<?php
// Guest workload for tests/perf/bench.py (jit.php, jit.php-warmup): code PHP's OPcache JIT writes
// at run time (the tracing JIT, enabled on the command line in workloads.py). Each round includes
// a new file of functions (compiled by OPcache, and their hot loops traced and compiled to machine
// code anew) and sends values of several types through the same functions (traces that exit to
// side traces, which the JIT links in by patching the code it wrote). Prints the first round's
// milliseconds (the warm-up) and the median of the rounds after the fifth (the steady state).

const ROUNDS = 25;

function mix($values, $n) {
    $acc = 0;
    for ($i = 0; $i < $n; ++$i) {
        $v = $values[$i % count($values)];
        $acc = ($acc + (is_int($v) ? $v : (is_float($v) ? (int)$v : strlen($v)))) % 1000003;
    }
    return $acc;
}

$dir = sys_get_temp_dir() . '/php-jit-' . getmypid();
@mkdir($dir);
$times = [];
$check = 0;
for ($r = 0; $r < ROUNDS; ++$r) {
    $start = hrtime(true);
    $source = "<?php\n";
    for ($k = 0; $k < 40; ++$k) {
        $m = $k + 3;
        $source .= "function f{$r}_{$k}(\$x) { \$y = \$x; for (\$i = 0; \$i < 8; ++\$i) "
            . "\$y = (\$y * $m + $r) % 1000003; return \$y; }\n";
    }
    file_put_contents("$dir/r$r.php", $source);
    include "$dir/r$r.php";
    for ($k = 0; $k < 40; ++$k) {
        $f = "f{$r}_{$k}";
        for ($i = 0; $i < 4000; ++$i) $check = ($check + $f($i)) % 1000003;
    }
    $values = [1, 2.5, 'abc', 3, 'de', 4.25];
    $check = ($check + mix(array_slice($values, 0, 2 + $r % 5), 60000)) % 1000003;
    $times[] = (hrtime(true) - $start) / 1e6;
    unlink("$dir/r$r.php");
}
@rmdir($dir);
$steady = array_slice($times, 5);
sort($steady);
printf("php-jit-warmup %.2f ms %d\n", $times[0], $check);
printf("php-jit %.2f ms %d\n", $steady[count($steady) >> 1], ROUNDS - 5);
