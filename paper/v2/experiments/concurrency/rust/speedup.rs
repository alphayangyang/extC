use std::time::Instant;

const N: i64 = 800000000;
const MASK: i64 = 4611686018427387903;

fn range_sum(lo: i64, hi: i64) -> i64 {
    let mut s: i64 = 0;
    for i in lo..hi {
        s = (s + i * i) & MASK;
    }
    s
}

fn shard(tasks: i64) -> i64 {
    let mut sums = vec![0i64; tasks as usize];
    std::thread::scope(|sc| {
        for (k, slot) in sums.iter_mut().enumerate() {
            let lo = k as i64 * N / tasks;
            let hi = (k as i64 + 1) * N / tasks;
            sc.spawn(move || {
                *slot = range_sum(lo, hi);
            });
        }
    });
    let mut acc: i64 = 0;
    for v in sums {
        acc ^= v;
    }
    acc
}

fn main() {
    println!("serial_check={}", range_sum(0, N));
    for t in [1i64, 2, 4, 8] {
        let t0 = Instant::now();
        let acc = shard(t);
        let dt = t0.elapsed();
        println!("tasks={} ms={} check={}", t, dt.as_millis(), acc);
    }
}
