package main

import (
	"fmt"
	"runtime"
	"sync"
	"sync/atomic"
	"time"
)

func main() {
	runtime.GOMAXPROCS(2)
	for trial := 0; trial < 20; trial++ {
		var stop atomic.Bool
		started := make(chan struct{}, 2)
		var spinners sync.WaitGroup
		for i := 0; i < 2; i++ {
			spinners.Add(1)
			go func() {
				defer spinners.Done()
				started <- struct{}{}
				for !stop.Load() {
				}
			}()
		}
		<-started
		<-started
		// Both Ps can be occupied in loops without calls. The timer and GC require
		// asynchronous preemption, and GC also unwinds the interrupted stacks.
		time.Sleep(30 * time.Millisecond)
		runtime.GC()
		stop.Store(true)
		spinners.Wait()
	}
	fmt.Println("Go async preemption and GC OK")
}
