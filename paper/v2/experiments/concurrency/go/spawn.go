package main

import (
    "fmt"
    "sync"
    "time"
)

func noop(x int64) int64 { return x + 1 }

func main() {
    const rounds = 200000
    const warm = 2000
    var acc int64
    for i := 0; i < warm; i++ {
        var wg sync.WaitGroup
        wg.Add(1)
        go func() { defer wg.Done() }()
        wg.Wait()
    }
    t0 := time.Now()
    for i := 0; i < rounds; i++ {
        var wg sync.WaitGroup
        wg.Add(1)
        go func() { acc += 1; wg.Done() }()
        wg.Wait()
    }
    dt := time.Since(t0)
    fmt.Printf("spawn_us=%.2f total_ns=%d acc=%d\n", float64(dt.Nanoseconds())/rounds/1000.0, dt.Nanoseconds(), acc)
}
