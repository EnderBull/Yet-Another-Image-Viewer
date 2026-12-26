// SPDX-License-Identifier: GPL-3.0-or-later
use stet::{Interpreter, PageBackground};

// Runs only in the disposable, job-limited worker. No search paths, host
// files or installed interpreters. All coordinates are PostScript points.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn draw_postscript(
    source: *const u8, len: usize, output: *mut u8, w: u32, h: u32,
    left: f64, bottom: f64, sx: f64, sy: f64,
) -> bool {
    stet::deny_host_access();
    let bytes = unsafe { std::slice::from_raw_parts(source, len) };
    let mut program = format!(
        "<< /PageSize [{w} {h}] >> setpagedevice\n{sx:.10} {sy:.10} scale {:.10} {:.10} translate\n",
        -left, -bottom,
    ).into_bytes();
    // Some old Illustrator exports omit the Adobe printing procset.
    // Real procsets in the file take precedence over these path aliases.
    if bytes[..bytes.len().min(4096)].windows(11).any(|s| s == b"Illustrator") {
        program.extend_from_slice(include_bytes!("paths.ps"));
        program.push(b'\n');
    }
    program.extend_from_slice(bytes);
    program.extend_from_slice(b"\nshowpage\n");
    let mut engine = Interpreter::builder().safer().page_background(PageBackground::Transparent).build();
    let Ok(pages) = engine.render(&program, 72.0) else { return false };
    let Some(page) = pages.first() else { return false };
    let n = w as usize * h as usize * 4;
    if page.width != w || page.height != h || page.rgba.len() != n { return false; }
    let dest = unsafe { std::slice::from_raw_parts_mut(output, n) };
    let mut visible = false;
    for (src, dst) in page.rgba.chunks_exact(4).zip(dest.chunks_exact_mut(4)) {
        let a = src[3] as u16;
        visible |= a != 0;
        let mul = |c: u8| ((c as u16 * a + 127) / 255) as u8;
        dst.copy_from_slice(&[mul(src[2]), mul(src[1]), mul(src[0]), src[3]]);
    }
    visible
}
