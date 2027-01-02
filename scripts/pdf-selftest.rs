//! Host-side tests for the native PDF parser (apps/src/pdf.rs).
//!
//! Builds small synthetic PDFs in memory: a classic xref file with outlines,
//! embedded Chinese CID font / ToUnicode, paths, image and form XObjects,
//! inline images and a rotated page; a PDF 1.5 file using xref streams, an
//! object stream and a PNG Up predictor; a broken-startxref recovery case;
//! an incremental update with /Prev; and ToUnicode bfrange forms.

extern crate alloc;

#[path = "../apps/src/inflate.rs"]
mod inflate;

#[path = "../apps/src/pdf.rs"]
mod pdf;

use pdf::{PageContent, PdfDoc};

fn zlib_stored(data: &[u8]) -> Vec<u8> {
    let mut out = vec![0x78u8, 0x01];
    let mut i = 0usize;
    loop {
        let n = (data.len() - i).min(65535);
        let last = if i + n >= data.len() { 1u8 } else { 0u8 };
        out.push(last);
        out.extend_from_slice(&(n as u16).to_le_bytes());
        out.extend_from_slice(&(!(n as u16)).to_le_bytes());
        out.extend_from_slice(&data[i..i + n]);
        i += n;
        if last == 1 { break; }
    }
    let (mut a, mut b) = (1u32, 0u32);
    for &x in data {
        a = (a + x as u32) % 65521;
        b = (b + a) % 65521;
    }
    out.extend_from_slice(&((b << 16) | a).to_be_bytes());
    out
}

fn stream_obj(data: &[u8], extra: &str) -> Vec<u8> {
    let mut b = Vec::new();
    b.extend_from_slice(format!("<< /Length {} {} >>\nstream\n", data.len(), extra).as_bytes());
    b.extend_from_slice(data);
    b.extend_from_slice(b"\nendstream");
    b
}

struct Builder {
    objs: Vec<(u32, Vec<u8>)>,
}

impl Builder {
    fn new() -> Self { Builder { objs: Vec::new() } }
    fn add(&mut self, n: u32, body: &str) { self.objs.push((n, body.as_bytes().to_vec())); }
    fn add_bytes(&mut self, n: u32, body: Vec<u8>) { self.objs.push((n, body)); }
    fn stream(&mut self, n: u32, data: &[u8], extra: &str) {
        self.objs.push((n, stream_obj(data, extra)));
    }
    fn build(&self, root: u32, info: Option<u32>) -> Vec<u8> {
        let maxn = self.objs.iter().map(|(n, _)| *n).max().unwrap_or(0) as usize + 1;
        let mut offs = vec![None; maxn];
        let mut out = b"%PDF-1.5\n%\xe2\xe3\xcf\xd3\n".to_vec();
        for (n, body) in &self.objs {
            offs[*n as usize] = Some(out.len());
            out.extend_from_slice(format!("{} 0 obj\n", n).as_bytes());
            out.extend_from_slice(body);
            out.extend_from_slice(b"\nendobj\n");
        }
        let xref = out.len();
        out.extend_from_slice(format!("xref\n0 {}\n", maxn).as_bytes());
        out.extend_from_slice(b"0000000000 65535 f \n");
        for i in 1..maxn {
            if let Some(o) = offs[i] {
                out.extend_from_slice(format!("{:010} 00000 n \n", o).as_bytes());
            } else {
                out.extend_from_slice(b"0000000000 00000 f \n");
            }
        }
        out.extend_from_slice(format!("trailer\n<< /Size {} /Root {} 0 R", maxn, root).as_bytes());
        if let Some(i) = info {
            out.extend_from_slice(format!(" /Info {} 0 R", i).as_bytes());
        }
        out.extend_from_slice(format!(" >>\nstartxref\n{}\n%%EOF\n", xref).as_bytes());
        out
    }
}

fn find_last_xref(data: &[u8]) -> usize {
    let key = b"startxref";
    let mut pos = 0;
    while pos + key.len() < data.len() {
        if &data[pos..pos + key.len()] == key {
            let mut i = pos + key.len();
            while i < data.len() && !data[i].is_ascii_digit() { i += 1; }
            let mut v = 0usize;
            while i < data.len() && data[i].is_ascii_digit() {
                v = v * 10 + (data[i] - b'0') as usize;
                i += 1;
            }
            return v;
        }
        pos += 1;
    }
    0
}

struct T {
    pass: u32,
    fail: u32,
}
impl T {
    fn check(&mut self, name: &str, ok: bool) {
        if ok { self.pass += 1; } else { self.fail += 1; println!("FAIL {}", name); }
    }
    fn text_has(&mut self, name: &str, c: &PageContent, s: &str) {
        let ok = c.texts.iter().any(|t| t.text == s);
        if !ok {
            println!("FAIL {}: texts={:?}", name, c.texts.iter().map(|t| t.text.as_str()).collect::<Vec<_>>());
        }
        self.check(name, ok);
    }
}

fn close(a: f32, b: f32) -> bool { (a - b).abs() < 0.05 }

fn sample1() -> Vec<u8> {
    let mut b = Builder::new();
    b.add(1, "<< /Type /Catalog /Pages 2 0 R /Outlines 6 0 R >>");
    b.add(2, "<< /Type /Pages /Kids [3 0 R 4 0 R] /Count 2 /MediaBox [0 0 612 792] >>");
    b.add(3, "<< /Type /Page /Parent 2 0 R /Contents 5 0 R /Resources << /Font << /F1 7 0 R /F2 8 0 R >> /XObject << /Im1 13 0 R /Fm1 14 0 R >> >> >>");
    b.add(4, "<< /Type /Page /Parent 2 0 R /Contents 10 0 R /MediaBox [0 0 400 300] /Rotate 90 /Resources << /Font << /F1 7 0 R >> >> >>");
    let content = b"BT /F1 24 Tf 72 720 Td (Hello PDF!) Tj ET\n\
BT /F2 24 Tf 1 0 0 1 72 680 Tm <00010002> Tj ET\n\
1 0 0 RG 2 w 72 600 200 80 re S\n\
0.2 0.4 0.8 rg 72 500 100 50 re f\n\
BT /F1 12 Tf 0 0 1 rg 72 450 Td [(AB) -200 (CD)] TJ ET\n\
q 100 0 0 100 300 300 cm /Im1 Do Q\n\
q 1 0 0 1 100 100 cm /Fm1 Do Q\n\
BT 72 400 Td (Before) Tj ET\n\
BI /W 1 /H 1 /CS /G /BPC 8 ID x EI\n\
BT 72 380 Td (After) Tj ET\n";
    b.stream(5, content, "");
    b.add(6, "<< /Type /Outlines /First 9 0 R /Last 9 0 R /Count 1 >>");
    let widths = format!("[{}]", vec!["500"; 95].join(" "));
    b.add(7, &format!("<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica /FirstChar 32 /LastChar 126 /Widths {} >>", widths));
    b.add(8, "<< /Type /Font /Subtype /Type0 /BaseFont /TestCJK /Encoding /Identity-H /DescendantFonts [11 0 R] /ToUnicode 12 0 R >>");
    b.add(9, "<< /Title (Chapter 1) /Parent 6 0 R /Dest [3 0 R /Fit] >>");
    let c2 = b"BT /F1 12 Tf 20 200 Td (Page Two) Tj ET\n0 0 1 rg 20 220 100 30 re f\n";
    b.stream(10, &zlib_stored(c2), "/Filter /FlateDecode");
    b.add(11, "<< /Type /Font /Subtype /CIDFontType2 /BaseFont /TestCJK /DW 1000 /W [0 [1000 1000]] >>");
    let cmap = b"/CIDInit /ProcSet findresource begin\n12 dict begin\nbegincmap\n\
1 begincodespacerange\n<0000> <FFFF>\nendcodespacerange\n\
2 beginbfchar\n<0001> <4F60>\n<0002> <597D>\nendbfchar\n\
endcmap\nCMapName currentdict /CMap defineresource pop\nend\nend\n";
    b.stream(12, cmap, "");
    b.add_bytes(13, stream_obj(&[255, 0, 0], "/Type /XObject /Subtype /Image /Width 1 /Height 1 /ColorSpace /DeviceRGB /BitsPerComponent 8"));
    b.stream(14, b"0 1 0 rg 0 0 50 50 re f", "/Type /XObject /Subtype /Form /BBox [0 0 100 100]");
    b.add(15, "<< /Title (Test Title) >>");
    b.build(1, Some(15))
}

fn test_classic(t: &mut T) {
    let data = sample1();
    let mut doc = match PdfDoc::open(&data) {
        Ok(d) => d,
        Err(e) => { println!("FAIL open classic: {}", e); t.fail += 1; return; }
    };
    t.check("title", doc.title() == "Test Title");
    t.check("page_count", doc.page_count() == 2);
    t.check("outline len", doc.outline().len() == 1);
    if let Some(o) = doc.outline().first() {
        t.check("outline title", o.title == "Chapter 1");
        t.check("outline page", o.page == 0);
        t.check("outline depth", o.depth == 0);
    }
    let p0 = doc.page(0).cloned();
    t.check("page0 size", p0.as_ref().map_or(false, |p| p.width() == 612.0 && p.height() == 792.0 && p.display_size() == (612.0, 792.0)));
    let c = match doc.extract_page(0) {
        Ok(c) => c,
        Err(e) => { println!("FAIL extract page0: {}", e); t.fail += 1; return; }
    };
    t.text_has("text Hello", &c, "Hello PDF!");
    t.text_has("text cjk", &c, "你好");
    t.text_has("text ABCD", &c, "ABCD");
    t.text_has("text Before", &c, "Before");
    t.text_has("text After", &c, "After");
    t.check("text count", c.texts.len() == 5);
    if let Some(h) = c.texts.iter().find(|x| x.text == "Hello PDF!") {
        t.check("hello x", close(h.x, 72.0));
        t.check("hello y", close(h.y, 72.0));
        t.check("hello size", close(h.size, 24.0));
        t.check("hello width", close(h.width, 120.0));
        t.check("hello color", h.color == 0);
        t.check("hello visible", !h.invisible);
    }
    if let Some(h) = c.texts.iter().find(|x| x.text == "你好") {
        t.check("cjk x", close(h.x, 72.0));
        t.check("cjk y", close(h.y, 112.0));
        t.check("cjk size", close(h.size, 24.0));
        t.check("cjk width", close(h.width, 48.0));
    }
    if let Some(h) = c.texts.iter().find(|x| x.text == "ABCD") {
        t.check("tj width", close(h.width, 26.4));
        t.check("tj color", h.color == 0x0000FF);
    }
    let mut found_stroke = false;
    let mut found_fill = false;
    let mut found_form = false;
    for p in &c.paths {
        if p.fill.is_none() && p.stroke == Some(0xFF0000) && close(p.width, 2.0) {
            found_stroke = true;
            t.check("stroke pts", p.subpaths.len() == 1 && p.subpaths[0].pts.len() == 4);
            if !p.subpaths.is_empty() && p.subpaths[0].pts.len() == 4 {
                let pts = &p.subpaths[0].pts;
                t.check("stroke rect tl/br", close(pts[0][0], 72.0) && close(pts[0][1], 192.0)
                    && close(pts[2][0], 272.0) && close(pts[2][1], 112.0));
            }
        }
        if p.fill == Some(0x3366CC) && p.stroke.is_none() {
            found_fill = true;
            t.check("fill rect pts", p.subpaths.len() == 1 && p.subpaths[0].pts.len() == 4
                && close(p.subpaths[0].pts[0][0], 72.0) && close(p.subpaths[0].pts[0][1], 292.0));
        }
        if p.fill == Some(0x00FF00) {
            found_form = true;
            t.check("form rect", p.subpaths.len() == 1 && close(p.subpaths[0].pts[0][0], 100.0)
                && close(p.subpaths[0].pts[0][1], 692.0));
        }
    }
    t.check("stroke path", found_stroke);
    t.check("fill path", found_fill);
    t.check("form path", found_form);
    t.check("image count", c.images.len() == 1);
    if let Some(im) = c.images.first() {
        t.check("image placement", close(im.x, 300.0) && close(im.y, 392.0) && close(im.w, 100.0) && close(im.h, 100.0));
        t.check("image pixels", im.px_w == 1 && im.px_h == 1 && im.data == vec![255, 0, 0]);
    }
    let all = c.text_all();
    t.check("text_all contains", all.contains("Hello PDF!") && all.contains("你好") && all.contains("ABCD"));

    let p1 = doc.page(1).cloned();
    t.check("page1 rotate size", p1.as_ref().map_or(false, |p| p.rotate == 90 && p.width() == 400.0 && p.height() == 300.0 && p.display_size() == (300.0, 400.0)));
    let c2 = doc.extract_page(1).unwrap();
    t.text_has("page2 text", &c2, "Page Two");
    if let Some(h) = c2.texts.iter().find(|x| x.text == "Page Two") {
        t.check("page2 y", close(h.y, 100.0));
    }
    t.check("page2 fill", c2.paths.iter().any(|p| p.fill == Some(0x0000FF)));

    t.check("not a pdf", PdfDoc::open(b"not a pdf").is_err());
    t.check("empty pdf", PdfDoc::open(b"%PDF-1.4\n%%EOF\n").is_err());
}

fn build_xref_stream() -> Vec<u8> {
    let mut out = b"%PDF-1.5\n%\xe2\xe3\xcf\xd3\n".to_vec();
    let inner: [&[u8]; 4] = [
        b"<< /Type /Catalog /Pages 2 0 R /Outlines 8 0 R >>",
        b"<< /Type /Pages /Kids [3 0 R] /Count 1 /MediaBox [0 0 400 300] >>",
        b"<< /Type /Page /Parent 2 0 R /Contents 6 0 R /Resources << /Font << /F1 9 0 R >> >> >>",
        b"<< /Title <FEFF005000440046> >>",
    ];
    let mut hdr = Vec::new();
    let mut body = Vec::new();
    for (i, data) in inner.iter().enumerate() {
        hdr.extend_from_slice(format!("{} {} ", i + 1, body.len()).as_bytes());
        body.extend_from_slice(data);
        body.push(b' ');
    }
    let first = hdr.len();
    let mut objstm = hdr;
    objstm.extend_from_slice(&body);
    let z = zlib_stored(&objstm);
    let off5 = out.len();
    out.extend_from_slice(format!("5 0 obj\n<< /Type /ObjStm /N 4 /First {} /Filter /FlateDecode /Length {} >>\nstream\n", first, z.len()).as_bytes());
    out.extend_from_slice(&z);
    out.extend_from_slice(b"\nendstream\nendobj\n");

    let content = zlib_stored(b"BT /F1 18 Tf 20 150 Td (ObjStm OK) Tj ET\n0 1 0 rg 10 10 50 40 re f\n");
    let off6 = out.len();
    out.extend_from_slice(format!("6 0 obj\n<< /Filter /FlateDecode /Length {} >>\nstream\n", content.len()).as_bytes());
    out.extend_from_slice(&content);
    out.extend_from_slice(b"\nendstream\nendobj\n");

    let off8 = out.len();
    out.extend_from_slice(b"8 0 obj\n<< /Type /Outlines /First 10 0 R /Last 10 0 R /Count 1 >>\nendobj\n");
    let off9 = out.len();
    let widths = format!("[{}]", vec!["500"; 95].join(" "));
    out.extend_from_slice(format!("9 0 obj\n<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica /FirstChar 32 /LastChar 126 /Widths {} >>\nendobj\n", widths).as_bytes());
    let off10 = out.len();
    out.extend_from_slice(b"10 0 obj\n<< /Title (Start) /Dest [3 0 R /XYZ 0 300 0] >>\nendobj\n");

    let xref_off = out.len();
    let size = 11usize;
    let mut rows: Vec<[u8; 4]> = Vec::new();
    rows.push([0, 0, 0, 255]);
    for i in 0..4u16 {
        rows.push([2, 0, 5, i as u8]);
    }
    rows.push([1, (off5 >> 8) as u8, off5 as u8, 0]);
    rows.push([1, (off6 >> 8) as u8, off6 as u8, 0]);
    rows.push([1, (xref_off >> 8) as u8, xref_off as u8, 0]);
    rows.push([1, (off8 >> 8) as u8, off8 as u8, 0]);
    rows.push([1, (off9 >> 8) as u8, off9 as u8, 0]);
    rows.push([1, (off10 >> 8) as u8, off10 as u8, 0]);
    let mut raw = Vec::new();
    let mut prev = [0u8; 4];
    for r in &rows {
        raw.push(2);
        for i in 0..4 { raw.push(r[i].wrapping_sub(prev[i])); }
        prev = *r;
    }
    let z = zlib_stored(&raw);
    out.extend_from_slice(format!("7 0 obj\n<< /Type /XRef /Size {} /W [1 2 1] /Root 1 0 R /Info 4 0 R /Filter /FlateDecode /DecodeParms << /Predictor 12 /Columns 4 >> /Length {} >>\nstream\n", size, z.len()).as_bytes());
    out.extend_from_slice(&z);
    out.extend_from_slice(b"\nendstream\nendobj\n");
    out.extend_from_slice(format!("startxref\n{}\n%%EOF\n", xref_off).as_bytes());
    out
}

fn test_xref_stream(t: &mut T) {
    let data = build_xref_stream();
    let mut doc = match PdfDoc::open(&data) {
        Ok(d) => d,
        Err(e) => { println!("FAIL open xref stream: {}", e); t.fail += 1; return; }
    };
    t.check("xref title", doc.title() == "PDF");
    t.check("xref pages", doc.page_count() == 1);
    t.check("xref outline", doc.outline().len() == 1 && doc.outline()[0].title == "Start");
    let c = match doc.extract_page(0) {
        Ok(c) => c,
        Err(e) => { println!("FAIL extract xref page: {}", e); t.fail += 1; return; }
    };
    t.text_has("xref text", &c, "ObjStm OK");
    if let Some(h) = c.texts.first() {
        t.check("xref text pos", close(h.x, 20.0) && close(h.y, 150.0) && close(h.size, 18.0) && close(h.width, 81.0));
    }
    t.check("xref path", c.paths.len() == 1 && c.paths[0].fill == Some(0x00FF00));
}

fn test_recovery(t: &mut T) {
    let mut data = sample1();
    /* zero the last startxref offset, forcing the linear object scan */
    let pos = data.windows(9).rposition(|w| w == b"startxref").unwrap();
    let mut i = pos + 9;
    while i < data.len() && !data[i].is_ascii_digit() { i += 1; }
    while i < data.len() && data[i].is_ascii_digit() { data[i] = b'0'; i += 1; }
    let mut doc = match PdfDoc::open(&data) {
        Ok(d) => d,
        Err(e) => { println!("FAIL recovery open: {}", e); t.fail += 1; return; }
    };
    t.check("recovery pages", doc.page_count() == 2);
    let c = doc.extract_page(0).unwrap();
    t.text_has("recovery text", &c, "Hello PDF!");
    t.check("recovery outline", doc.outline().len() == 1);
}

fn test_incremental(t: &mut T) {
    let mut b = Builder::new();
    b.add(1, "<< /Type /Catalog /Pages 2 0 R >>");
    b.add(2, "<< /Type /Pages /Kids [3 0 R] /Count 1 /MediaBox [0 0 300 300] >>");
    b.add(3, "<< /Type /Page /Parent 2 0 R /Contents 4 0 R /Resources << /Font << /F1 5 0 R >> >> >>");
    b.stream(4, b"BT /F1 12 Tf 20 200 Td (Old) Tj ET", "");
    let widths = format!("[{}]", vec!["500"; 95].join(" "));
    b.add(5, &format!("<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica /FirstChar 32 /LastChar 126 /Widths {} >>", widths));
    let mut data = b.build(1, None);
    let old_xref = find_last_xref(&data);
    /* append an incremental update: new page object 3 and content 6 */
    let off3 = data.len();
    data.extend_from_slice(b"3 0 obj\n<< /Type /Page /Parent 2 0 R /Contents 6 0 R /Resources << /Font << /F1 5 0 R >> >> >>\nendobj\n");
    let off6 = data.len();
    data.extend_from_slice(b"6 0 obj\n<< /Length 44 >>\nstream\nBT /F1 12 Tf 20 200 Td (New) Tj ET           \nendstream\nendobj\n");
    let new_xref = data.len();
    data.extend_from_slice(format!("xref\n3 1\n{:010} 00000 n \n6 1\n{:010} 00000 n \ntrailer\n<< /Size 7 /Root 1 0 R /Prev {} >>\nstartxref\n{}\n%%EOF\n", off3, off6, old_xref, new_xref).as_bytes());
    let mut doc = match PdfDoc::open(&data) {
        Ok(d) => d,
        Err(e) => { println!("FAIL incremental open: {}", e); t.fail += 1; return; }
    };
    t.check("incremental pages", doc.page_count() == 1);
    let c = doc.extract_page(0).unwrap();
    t.text_has("incremental text", &c, "New");
    t.check("incremental old gone", !c.texts.iter().any(|x| x.text == "Old"));
}

fn test_tounicode_ranges(t: &mut T) {
    let mut b = Builder::new();
    b.add(1, "<< /Type /Catalog /Pages 2 0 R >>");
    b.add(2, "<< /Type /Pages /Kids [3 0 R] /Count 1 /MediaBox [0 0 300 200] >>");
    b.add(3, "<< /Type /Page /Parent 2 0 R /Contents 4 0 R /Resources << /Font << /F2 5 0 R >> >> >>");
    b.stream(4, b"BT /F2 12 Tf 20 100 Td <00010002000300100011> Tj ET", "");
    b.add(5, "<< /Type /Font /Subtype /Type0 /BaseFont /X /Encoding /Identity-H /DescendantFonts [6 0 R] /ToUnicode 7 0 R >>");
    b.add(6, "<< /Type /Font /Subtype /CIDFontType2 /BaseFont /X /DW 1000 /W [0 [1000 1000 1000 1000 1000]] >>");
    let cmap = b"/CIDInit /ProcSet findresource begin\n12 dict begin\nbegincmap\n\
1 begincodespacerange\n<0000> <FFFF>\nendcodespacerange\n\
2 beginbfrange\n<0001> <0003> <0041>\n<0010> <0011> [<4E2D> <6587>]\nendbfrange\n\
endcmap\nCMapName currentdict /CMap defineresource pop\nend\nend\n";
    b.stream(7, cmap, "");
    let data = b.build(1, None);
    let mut doc = PdfDoc::open(&data).expect("open tounicode");
    let c = doc.extract_page(0).unwrap();
    t.text_has("bfrange increment+array", &c, "ABC中文");
    if let Some(h) = c.texts.first() {
        t.check("bfrange width", close(h.width, 60.0));
    }
    t.check("decode utf16", pdf::decode_pdf_string(&[0xFE, 0xFF, 0x4F, 0x60, 0x59, 0x7D]) == "你好");
    t.check("decode pdfdoc", pdf::decode_pdf_string(&[0x93, b'q', 0x94]) == "\u{201C}q\u{201D}");

    /* named destination + GoTo action in an outline item */
    let mut b2 = Builder::new();
    b2.add(1, "<< /Type /Catalog /Pages 2 0 R /Outlines 6 0 R /Dests << /Intro 8 0 R >> >>");
    b2.add(2, "<< /Type /Pages /Kids [3 0 R 4 0 R] /Count 2 /MediaBox [0 0 300 200] >>");
    b2.add(3, "<< /Type /Page /Parent 2 0 R /Contents 5 0 R /Resources << >> >>");
    b2.add(4, "<< /Type /Page /Parent 2 0 R /Contents 5 0 R /Resources << >> >>");
    b2.stream(5, b"", "");
    b2.add(6, "<< /Type /Outlines /First 7 0 R /Last 7 0 R /Count 1 >>");
    b2.add(7, "<< /Title (Jump) /Parent 6 0 R /A << /S /GoTo /D /Intro >> >>");
    b2.add(8, "[4 0 R /Fit]");
    let data2 = b2.build(1, None);
    let doc2 = PdfDoc::open(&data2).expect("open named dest");
    t.check("named dest outline", doc2.outline().len() == 1 && doc2.outline()[0].page == 1 && doc2.outline()[0].title == "Jump");
}

fn main() {
    let mut t = T { pass: 0, fail: 0 };
    test_classic(&mut t);
    test_xref_stream(&mut t);
    test_recovery(&mut t);
    test_incremental(&mut t);
    test_tounicode_ranges(&mut t);
    println!("{} checks / {} failures", t.pass, t.fail);
    if t.fail != 0 { std::process::exit(1); }
}
