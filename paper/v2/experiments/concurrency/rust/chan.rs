use std::sync::mpsc::sync_channel;
use std::time::Instant;

const PRODUCERS: i64 = 4;
const PER: i64 = 250000;

fn main() {
    let total = PRODUCERS * PER;
    let (tx, rx) = sync_channel::<i64>(1024);
    let t0 = Instant::now();
    for k in 0..PRODUCERS {
        let tx = tx.clone();
        std::thread::spawn(move || {
            let base = k * PER;
            for i in 0..PER {
                tx.send(base + i).unwrap();
            }
        });
    }
    drop(tx);
    let mut sum = 0i64;
    let mut got = 0i64;
    while got < total {
        sum += rx.recv().unwrap();
        got += 1;
    }
    let dt = t0.elapsed();
    println!("chan_ms={:.1} total_ns={} sum={} got={}", dt.as_nanos() as f64 / 1e6, dt.as_nanos(), sum, got);
}
