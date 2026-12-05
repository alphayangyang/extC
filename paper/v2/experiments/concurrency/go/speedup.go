package main

import (
    "fmt"
    "sync"
    "time"
)

const N = 800000000
const mask = int64(4611686018427387903)

func rangeSum(lo, hi int64) int64 {
    s := int64(0)
    for i := lo; i < hi; i++ {
        s = (s + i*i) & mask
    }
    return s
}

// shard sums the range over tasks goroutines and XORs the partial results, so
// the work is observable and cannot be optimized away.
func shard(tasks int) int64 {
    partial := make([]int64, tasks)
    var wg sync.WaitGroup
    for k := 0; k < tasks; k++ {
        lo := int64(k) * N / int64(tasks)
        hi := int64(k+1) * N / int64(tasks)
        wg.Add(1)
        go func(k int, lo, hi int64) { defer wg.Done(); partial[k] = rangeSum(lo, hi) }(k, lo, hi)
    }
    wg.Wait()
    acc := int64(0)
    for _, v := range partial {
        acc ^= v
    }
    return acc
}

func main() {
    fmt.Printf("serial_check=%d\n", rangeSum(0, N))
    for _, t := range []int{1, 2, 4, 8} {
        t0 := time.Now()
        acc := shard(t)
        dt := time.Since(t0)
        fmt.Printf("tasks=%d ms=%d check=%d\n", t, dt.Milliseconds(), acc)
    }
}
