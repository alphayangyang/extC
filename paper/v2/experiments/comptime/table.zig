extern fn write(fd: c_int, buf: [*]const u8, count: usize) isize;

const N: usize = 1000000;

const T: [N]u32 = blk: {
    @setEvalBranchQuota(20000000);
    var a: [N]u32 = undefined;
    var i: usize = 0;
    while (i < N) : (i += 1) {
        a[i] = @intCast((i *% 2654435761 +% 7 *% 40503) % 1000003);
    }
    break :blk a;
};

pub fn main() void {
    var s: u64 = 0;
    for (T) |x| s +%= x;
    var b: [8]u8 = @bitCast(s);
    _ = write(1, &b, 8);
}
