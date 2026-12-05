package main

import (
    "fmt"
    "time"
)

const rtt = 100000
const warm = 2000

func main() {
    toEcho := make(chan int64)
    toMain := make(chan int64)
    go func() {
        for v := range toEcho {
            toMain <- v + 1
        }
    }()
    for i := 0; i < warm; i++ {
        toEcho <- int64(i)
        <-toMain
    }
    t0 := time.Now()
    for i := 0; i < rtt; i++ {
        toEcho <- int64(i)
        <-toMain
    }
    dt := time.Since(t0)
    close(toEcho)
    fmt.Printf("rtt_ns=%.1f total_ns=%d\n", float64(dt.Nanoseconds())/rtt, dt.Nanoseconds())
}
