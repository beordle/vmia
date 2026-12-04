// The Go workload of tests/apps (go.stress): many goroutines, timers and tickers, a net/http
// server and client on loopback, channels and mutexes under contention, and GC pressure, with
// loops long enough for the runtime's asynchronous preemption (SIGURG) to fire. Prints one line
// whose value does not depend on scheduling, so the native and the vmia runs must print the same.
package main

import (
	"crypto/sha256"
	"fmt"
	"io"
	"net"
	"net/http"
	"os"
	"runtime"
	"sync"
	"sync/atomic"
	"time"
)

func check(err error) {
	if err != nil {
		fmt.Fprintln(os.Stderr, "stress:", err)
		os.Exit(1)
	}
}

// spin is a tight loop without calls: only asynchronous preemption can stop it.
func spin(n int) uint64 {
	var x uint64 = 1
	for i := 0; i < n; i++ {
		x = x*6364136223846793005 + 1442695040888963407
	}
	return x
}

func main() {
	start := time.Now()
	var total atomic.Uint64
	var wg sync.WaitGroup

	// 1. Goroutines and channels: 1000 workers on one channel.
	jobs := make(chan int, 64)
	for w := 0; w < 1000; w++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for j := range jobs {
				total.Add(uint64(j))
			}
		}()
	}
	for i := 0; i < 200000; i++ {
		jobs <- i
	}
	close(jobs)
	wg.Wait()

	// 2. Mutex contention.
	var mu sync.Mutex
	counter := 0
	for w := 0; w < 64; w++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for i := 0; i < 5000; i++ {
				mu.Lock()
				counter++
				mu.Unlock()
			}
		}()
	}
	wg.Wait()
	total.Add(uint64(counter))

	// 3. 2000 timers, then a ticker beside busy loops that only preemption can interrupt
	// (GOMAXPROCS is at most 4 here, so the spinners outnumber the Ps).
	var fired atomic.Int64
	for i := 0; i < 2000; i++ {
		wg.Add(1)
		time.AfterFunc(time.Duration(i%50)*time.Millisecond, func() { fired.Add(1); wg.Done() })
	}
	wg.Wait()
	total.Add(uint64(fired.Load()))
	ticks := 0
	ticker := time.NewTicker(5 * time.Millisecond)
	done := make(chan uint64)
	spinners := runtime.GOMAXPROCS(0) * 2
	for w := 0; w < spinners; w++ {
		go func() { done <- spin(100_000_000) }()
	}
	for spinners > 0 {
		select {
		case <-ticker.C:
			ticks++
		case <-done:
			spinners--
		}
	}
	ticker.Stop()
	if ticks == 0 {
		check(fmt.Errorf("no tick while the spinners ran (no preemption?)"))
	}

	// 4. GC pressure: many short-lived allocations, some kept.
	keep := make([][]byte, 0, 1024)
	for i := 0; i < 200000; i++ {
		b := make([]byte, 1024+i%4096)
		b[0] = byte(i)
		if i%200 == 0 {
			keep = append(keep, b)
		}
	}
	runtime.GC()
	var ms runtime.MemStats
	runtime.ReadMemStats(&ms)
	if ms.NumGC == 0 {
		check(fmt.Errorf("no GC cycle"))
	}
	total.Add(uint64(len(keep)))

	// 5. net/http server and client on loopback, 32 concurrent clients.
	ln, err := net.Listen("tcp", "127.0.0.1:0")
	check(err)
	body := make([]byte, 64*1024)
	for i := range body {
		body[i] = byte(i * 7)
	}
	srv := &http.Server{Handler: http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		w.Write(body)
	})}
	go srv.Serve(ln)
	client := &http.Client{Transport: &http.Transport{MaxIdleConnsPerHost: 32}, Timeout: 30 * time.Second}
	url := "http://" + ln.Addr().String() + "/"
	sums := make([][32]byte, 32)
	for c := 0; c < 32; c++ {
		wg.Add(1)
		go func(c int) {
			defer wg.Done()
			h := sha256.New()
			for i := 0; i < 50; i++ {
				resp, err := client.Get(url)
				check(err)
				_, err = io.Copy(h, resp.Body)
				check(err)
				resp.Body.Close()
			}
			copy(sums[c][:], h.Sum(nil))
		}(c)
	}
	wg.Wait()
	srv.Close()
	for c := 1; c < 32; c++ {
		if sums[c] != sums[0] {
			check(fmt.Errorf("client %d read different bytes", c))
		}
	}
	fmt.Printf("go-stress total=%d http=%x\n", total.Load(), sums[0][:8])
	fmt.Fprintf(os.Stderr, "go-stress: %d ticks, %d GCs, %v\n", ticks, ms.NumGC, time.Since(start))
}
