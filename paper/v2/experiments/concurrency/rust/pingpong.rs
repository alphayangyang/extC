use std::sync::mpsc::sync_channel;
use std::time::Instant;

const RTT: i64 = 100000;
const WARM: i64 = 2000;

fn main() {
    let (to_echo, from_main) = sync_channel::<i64>(0);
    let (to_main, from_echo) = sync_channel::<i64>(0);
    std::thread::spawn(move || {
        for v in from_main.iter() {
            if to_main.send(v + 1).is_err() { break; }
        }
    });
    for i in 0..WARM {
        to_echo.send(i).unwrap();
        let _ = from_echo.recv().unwrap();
    }
    let t0 = Instant::now();
    for i in 0..RTT {
        to_echo.send(i).unwrap();
        let _ = from_echo.recv().unwrap();
    }
    let dt = t0.elapsed();
    drop(to_echo);
    println!("rtt_ns={:.1} total_ns={}", dt.as_nanos() as f64 / RTT as f64, dt.as_nanos());
}
