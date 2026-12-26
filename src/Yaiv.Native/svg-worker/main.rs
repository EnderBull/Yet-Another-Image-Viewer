// SPDX-License-Identifier: GPL-3.0-or-later
//! One bounded render per job. The only input is a private mapping, never a file path.
use resvg::{tiny_skia, usvg};
use std::{env, process::ExitCode};
use windows_sys::Win32::{
    Foundation::CloseHandle,
    System::Memory::{FILE_MAP_WRITE, MapViewOfFile, OpenFileMappingW, UnmapViewOfFile},
};

const HEADER: usize = 16;

fn render(bytes: &mut [u8], len: usize, w: u32, h: u32) -> Option<()> {
    let (region, payload) = bytes.split_at_mut(HEADER);
    let (xml, rgba) = payload.split_at_mut(len);
    let mut fields = region.chunks_exact(4);
    let mut field = || Some(f32::from_le_bytes(fields.next()?.try_into().ok()?));
    let (x, y, width, height) = (field()?, field()?, field()?, field()?);
    if ![x, y, width, height].iter().all(|x| x.is_finite()) || width <= 0.0 || height <= 0.0 {
        return None;
    }

    // DirectWrite has already converted text into paths. Only inline bitmaps
    // are allowed. In particular, never use usvg's filesystem resolver.
    let options = usvg::Options {
        image_href_resolver: usvg::ImageHrefResolver {
            resolve_string: Box::new(|_, _| None),
            resolve_data: Box::new(|mime, data, _| match mime {
                "image/png" => Some(usvg::ImageKind::PNG(data)),
                "image/jpg" | "image/jpeg" => Some(usvg::ImageKind::JPEG(data)),
                "image/gif" => Some(usvg::ImageKind::GIF(data)),
                "image/webp" => Some(usvg::ImageKind::WEBP(data)),
                _ => None,
            }),
        },
        ..usvg::Options::default()
    };
    let tree = usvg::Tree::from_data(xml, &options).ok()?;
    let sx = w as f32 / width;
    let sy = h as f32 / height;
    let transform = tiny_skia::Transform::from_row(
        sx / tree.size().width(),
        0.,
        0.,
        sy / tree.size().height(),
        -x * sx,
        -y * sy,
    );
    let mut pixmap = tiny_skia::PixmapMut::from_bytes(rgba, w, h)?;
    resvg::render(&tree, transform, &mut pixmap);
    for pixel in rgba.chunks_exact_mut(4) {
        pixel.swap(0, 2); // Both renderers use premultiplied alpha.
    }
    Some(())
}

fn run() -> Option<()> {
    let mut args = env::args().skip(1);
    let name = args.next()?;
    if !name.starts_with(r"Local\YaivSvg-") || name.len() > 64 {
        return None;
    }
    let name: Vec<_> = name.encode_utf16().chain([0]).collect();
    let len: usize = args.next()?.parse().ok()?;
    let w: u32 = args.next()?.parse().ok()?;
    let h: u32 = args.next()?.parse().ok()?;
    if len == 0 || len > 64 << 20 || !(1..=16384).contains(&w) || !(1..=16384).contains(&h) {
        return None;
    }
    let total = HEADER + len + (w as usize * h as usize * 4);
    // SAFETY: MapViewOfFile checks the requested extent. The parent finishes
    // writing before starting us and waits for exit before accessing the view.
    unsafe {
        let handle = OpenFileMappingW(FILE_MAP_WRITE, 0, name.as_ptr());
        if handle.is_null() {
            return None;
        }
        let view = MapViewOfFile(handle, FILE_MAP_WRITE, 0, 0, total);
        CloseHandle(handle);
        if view.Value.is_null() {
            return None;
        }
        let result = render(
            std::slice::from_raw_parts_mut(view.Value.cast(), total),
            len,
            w,
            h,
        );
        UnmapViewOfFile(view);
        result
    }
}

fn main() -> ExitCode {
    if run().is_some() {
        ExitCode::SUCCESS
    } else {
        ExitCode::FAILURE
    }
}
