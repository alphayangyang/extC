package main

import (
    "fmt"
    "time"
)

const producers = 4
const per = 250000
const total = producers * per

func main() {
    c := make(chan int64, 1024)
    t0 := time.Now()
    for k := 0; k < producers; k++ {
        base := int64(k) * per
        go func(base int64) {
            for i := 0; i < per; i++ {
                c <- base + int64(i)
            }
        }(base)
    }
    var sum, got int64
    for got < total {
        sum += <-c
        got++
    }
    dt := time.Since(t0)
    fmt.Printf("chan_ms=%.1f total_ns=%d sum=%d got=%d\n", float64(dt.Nanoseconds())/1e6, dt.Nanoseconds(), sum, got)
}
