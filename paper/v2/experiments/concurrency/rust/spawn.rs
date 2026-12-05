use std::time::Instant;

fn noop(x: i64) -> i64 { x + 1 }

fn main() {
    let rounds = 2000;
    let warm = 200;
    let mut acc = 0i64;
    for i in 0..warm {
        let h = std::thread::spawn(move || noop(i));
        acc += h.join().unwrap();
    }
    let t0 = Instant::now();
    for i in 0..rounds {
        let h = std::thread::spawn(move || noop(i));
        acc += h.join().unwrap();
    }
    let dt = t0.elapsed();
    println!("spawn_us={:.2} total_ns={} acc={}", dt.as_nanos() as f64 / rounds as f64 / 1000.0, dt.as_nanos(), acc);
}
