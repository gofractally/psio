//! `psio::wasm_section`, the twin of `cpp/tests/wasm_section_tests.cpp`.
//!
//! `conformance/wasm-section-frame.bin` is the frame of the three bytes
//! `01 00 02`, read by both suites: a change to the magic or the layout in
//! either language fails its tests.

use psio::wasm_section::{
    custom_section, framed, framed_array, name_ok, name_reserved, unframed, FrameError,
    ModuleError, FRAME_HEAD_SIZE, FRAME_MAGIC, MAX_NAME_SIZE,
};

const PINNED: &[u8] = include_bytes!("../../../conformance/wasm-section-frame.bin");

const VECTORS: &[u8] = include_bytes!("../../../conformance/pssz-vectors.json");
const FOUR_MEBIBYTES: &[u8] = &[0xa5; 4 << 20];

psio::wasm_section!("psio.test", b"bytes of a test");
psio::wasm_section!("psio.test.file", PINNED,);
psio::wasm_section!("psio.test.file.large", VECTORS);
psio::wasm_section!("psio.test.four-mebibytes", FOUR_MEBIBYTES);

fn magic() -> Vec<u8> {
    PINNED[..16].to_vec()
}

fn u32le(value: u32) -> Vec<u8> {
    value.to_le_bytes().to_vec()
}

fn frame(contents: &[u8]) -> Vec<u8> {
    [magic(), u32le(contents.len() as u32), contents.to_vec()].concat()
}

fn join(parts: &[&[u8]]) -> Vec<u8> {
    parts.concat()
}

fn refused_for(section: &[u8], words: &str) -> bool {
    matches!(unframed(section), Err(error) if error.to_string().contains(words))
}

#[test]
fn a_frame_is_the_magic_the_size_the_bytes() {
    assert_eq!(PINNED.len(), 20 + 3);
    assert_eq!(&PINNED[16..], [0x03, 0x00, 0x00, 0x00, 0x01, 0x00, 0x02]);
    assert_eq!(FRAME_MAGIC.to_vec(), magic());
    assert_eq!(FRAME_HEAD_SIZE, 20);

    const CONTENTS: &[u8] = &[0x01, 0x00, 0x02];
    static MADE: [u8; FRAME_HEAD_SIZE + CONTENTS.len()] = framed_array(CONTENTS);
    assert_eq!(MADE.as_slice(), PINNED);
    assert_eq!(framed(CONTENTS), PINNED);
    assert_eq!(frame(CONTENTS), PINNED);

    const NOTHING: [u8; FRAME_HEAD_SIZE] = framed_array(&[]);
    assert_eq!(NOTHING.to_vec(), frame(&[]));
    assert_eq!(framed(&[]), frame(&[]));
}

#[test]
fn a_frame_of_mebibytes_is_made_at_compile_time() {
    static OF_A_FILE: [u8; FRAME_HEAD_SIZE + VECTORS.len()] = framed_array(VECTORS);
    static OF_FOUR: [u8; FRAME_HEAD_SIZE + FOUR_MEBIBYTES.len()] = framed_array(FOUR_MEBIBYTES);
    assert!(VECTORS.len() > 1 << 20);
    assert!(OF_A_FILE[..] == frame(VECTORS)[..]);
    assert!(OF_FOUR[..] == frame(FOUR_MEBIBYTES)[..]);
    assert!(unframed(&OF_A_FILE) == Ok(VECTORS));
    assert_eq!(unframed(&OF_FOUR).map(<[u8]>::len), Ok(4 << 20));
}

#[test]
fn one_frame_that_is_the_whole_section_is_taken() {
    let mut contents: Vec<u8> = (0..=255).collect();
    contents.extend([0u8; 64]);
    contents.extend(magic());
    contents.extend(b"tail");

    let section = frame(&contents);
    let taken = unframed(&section).unwrap();
    assert_eq!(taken, contents);
    assert!(std::ptr::eq(taken.as_ptr(), section[20..].as_ptr()));

    assert!(unframed(&frame(&[])).unwrap().is_empty());

    const MADE: [u8; FRAME_HEAD_SIZE + 2] = framed_array(b"ok");
    assert_eq!(unframed(&MADE).unwrap(), b"ok");
    assert_eq!(unframed(&framed(&contents)).unwrap(), contents);
}

#[test]
fn two_frames_joined_are_refused() {
    let one = frame(b"first");
    let two = frame(b"second, longer");

    assert!(unframed(&one).is_ok());
    for joined in [
        join(&[&one, &two]),
        join(&[&two, &one]),
        join(&[&one, &one]),
        join(&[&one, &one, &one]),
    ] {
        assert_eq!(unframed(&joined), Err(FrameError::SecondFrame));
        assert!(refused_for(&joined, "declared more than once"));
    }
}

#[test]
fn a_frame_longer_or_shorter_than_the_section_is_refused() {
    let whole = frame(b"contents");
    assert!(unframed(&whole).is_ok());

    let cut = &whole[..whole.len() - 1];
    assert_eq!(unframed(cut), Err(FrameError::CutShort { said: 8, has: 7 }));
    assert!(refused_for(cut, "cut short"));
    assert!(refused_for(
        &join(&[&magic(), &u32le(9), b"contents"]),
        "cut short"
    ));
    assert!(refused_for(
        &join(&[&magic(), &u32le(0xffff_ffff)]),
        "cut short"
    ));

    let longer = join(&[&whole, &[0]]);
    assert_eq!(
        unframed(&longer),
        Err(FrameError::BytesAfter { said: 8, has: 9 })
    );
    assert!(refused_for(&longer, "bytes after the frame"));
    assert!(refused_for(
        &join(&[&magic(), &u32le(7), b"contents"]),
        "bytes after the frame"
    ));
    assert!(refused_for(
        &join(&[&frame(&[]), b"x"]),
        "bytes after the frame"
    ));

    assert_eq!(unframed(&[]), Err(FrameError::TooShort { section: 0 }));
    assert!(refused_for(&[], "too short"));
    assert!(refused_for(&magic(), "too short"));
    assert!(refused_for(&join(&[&magic(), &[0, 0, 0]]), "too short"));

    let mut other = whole.clone();
    other[15] ^= 0xff;
    assert_eq!(unframed(&other), Err(FrameError::OtherMagic));
    assert!(refused_for(&other, "magic"));
    assert!(refused_for(
        b"bare bytes of some other tool, no frame",
        "magic"
    ));
}

#[test]
fn the_refusals_are_said_in_the_words_of_the_cpp_reader() {
    assert_eq!(
        FrameError::TooShort { section: 19 }.to_string(),
        "the section is 19 bytes: too short to be a frame, whose magic and size are 20"
    );
    assert_eq!(
        FrameError::OtherMagic.to_string(),
        "the section does not begin with the frame's magic"
    );
    assert_eq!(
        FrameError::CutShort { said: 9, has: 8 }.to_string(),
        "the frame says 9 bytes follow and the section has 8: it is cut short"
    );
    assert_eq!(
        FrameError::SecondFrame.to_string(),
        "a second frame follows the first: the section was declared more than once in the \
         program, and the linker joined the declarations"
    );
    assert_eq!(
        FrameError::BytesAfter { said: 7, has: 8 }.to_string(),
        "the frame says 7 bytes follow and the section has 8: there are bytes after the frame"
    );
}

#[test]
fn the_names_the_toolchain_owns_are_refused() {
    for name in [
        "name",
        "linking",
        "producers",
        "target_features",
        "dylink",
        "dylink.0",
        "reloc.CODE",
        "reloc.DATA",
        "reloc..debug_info",
        "reloc.",
        ".debug_info",
        ".debug_line",
        ".debug_",
        ".llvmbc",
        ".llvmcmd",
        "build_id",
    ] {
        assert!(name_reserved(name), "{name}");
        assert!(!name_ok(name), "{name}");
    }
    for name in [
        "names",
        "name.x",
        "my.name",
        "linking2",
        "producer",
        "target-features",
        "dylink.1",
        "reloc",
        "relocation",
        "debug_info",
        "x.debug_info",
        "psio.schema",
        "llvmbc",
        ".llvmbc2",
        ".llvm",
        "build_id.x",
        "build-id",
        "my.build_id",
    ] {
        assert!(!name_reserved(name), "{name}");
        assert!(name_ok(name), "{name}");
    }
    const REFUSED: bool = name_ok("producers");
    const TAKEN: bool = name_ok("psio.schema");
    assert!(!REFUSED);
    assert!(TAKEN);
}

#[test]
fn bytes_that_begin_with_the_magic_are_taken_whole() {
    let magic = magic();
    for contents in [
        magic.clone(),
        join(&[&magic, b"x"]),
        join(&[&magic, &magic]),
        join(&[&magic, &u32le(0)]),
        frame(&[]),
        frame(b"inner"),
        join(&[&frame(b"one"), &frame(b"two")]),
    ] {
        let section = frame(&contents);
        assert_eq!(unframed(&section).unwrap(), contents);
    }

    let inner = framed(b"in");
    let outer = framed(&inner);
    let first = unframed(&outer).unwrap();
    assert_eq!(first, inner);
    assert_eq!(unframed(first).unwrap(), b"in");
}

#[test]
fn every_byte_of_the_size_is_written_and_read() {
    let small: Vec<u8> = (0..300usize).map(|i| (i * 7 + 1) as u8).collect();
    assert_eq!(
        framed(&small),
        join(&[&magic(), &[0x2c, 0x01, 0x00, 0x00], &small])
    );
    let large: Vec<u8> = (0..70_000usize).map(|i| (i * 13 + 5) as u8).collect();
    assert_eq!(
        framed(&large),
        join(&[&magic(), &[0x70, 0x11, 0x01, 0x00], &large])
    );
    for contents in [&small, &large] {
        assert_eq!(unframed(&frame(contents)).unwrap(), contents.as_slice());
    }

    let eight = b"12345678";
    assert!(unframed(&join(&[&magic(), &u32le(8), eight])).is_ok());
    for size in [0x0000_0108, 0x0001_0008, 0x0100_0008, 0x8000_0008] {
        assert!(
            refused_for(&join(&[&magic(), &u32le(size), eight]), "cut short"),
            "{size:#x}"
        );
    }
    assert!(refused_for(
        &join(&[&magic(), &u32le(0x0001_0008), eight]),
        "65544 bytes follow"
    ));
    assert!(refused_for(
        &join(&[&magic(), &u32le(0x0100_0008), eight]),
        "16777224 bytes follow"
    ));

    let mut huge = join(&[&magic(), &[0x03, 0x00, 0x00, 0x01]]);
    huge.resize(huge.len() + 0x0100_0003, 0x5a);
    let taken = unframed(&huge).unwrap();
    assert_eq!(taken.len(), 0x0100_0003);
    assert!(std::ptr::eq(taken.as_ptr(), huge[20..].as_ptr()));
    huge.pop();
    assert!(refused_for(&huge, "cut short"));
    huge.push(0x5a);
    huge.push(0x5a);
    assert!(refused_for(&huge, "bytes after the frame"));
}

#[test]
fn the_characters_and_the_length_of_a_name() {
    assert!(name_ok("psio.schema"));
    assert!(name_ok("component-type:x"));
    for name in [
        "",
        "two words",
        "a\"b",
        "a\\b",
        "a\0b",
        "a\nb",
        "a\tb",
        "a\rb",
        "a\x7f",
        "a\u{80}",
        "a\u{ff}",
        "\nab",
        "ab\n",
        "a\x20",
    ] {
        assert!(!name_ok(name), "{name:?}");
    }
    assert!(name_ok("a\x21"));
    assert!(name_ok("a\x7e"));

    let mut taken = 0;
    for value in 0u8..=0x7f {
        let c = value as char;
        let in_the_middle = format!("a{c}b");
        assert_eq!(name_ok(&format!("{c}ab")), name_ok(&in_the_middle), "{value}");
        assert_eq!(name_ok(&format!("ab{c}")), name_ok(&in_the_middle), "{value}");
        if name_ok(&in_the_middle) {
            taken += 1;
            assert!((0x21..=0x7e).contains(&value));
        }
    }
    assert_eq!(taken, 92);

    assert_eq!(MAX_NAME_SIZE, 128);
    assert!(name_ok(&"n".repeat(127)));
    assert!(name_ok(&"n".repeat(128)));
    assert!(!name_ok(&"n".repeat(129)));
    assert!(!name_ok(&"n".repeat(1000)));
}

const HEADER: [u8; 8] = [0x00, b'a', b's', b'm', 0x01, 0x00, 0x00, 0x00];

fn leb(mut value: u32) -> Vec<u8> {
    let mut out = Vec::new();
    loop {
        let byte = (value & 0x7f) as u8;
        value >>= 7;
        if value == 0 {
            out.push(byte);
            return out;
        }
        out.push(byte | 0x80);
    }
}

fn section(id: u8, body: &[u8]) -> Vec<u8> {
    join(&[&[id], &leb(body.len() as u32), body])
}

fn custom(name: &str, contents: &[u8]) -> Vec<u8> {
    section(
        0,
        &join(&[&leb(name.len() as u32), name.as_bytes(), contents]),
    )
}

fn module(sections: &[Vec<u8>]) -> Vec<u8> {
    let mut out = HEADER.to_vec();
    for section in sections {
        out.extend(section);
    }
    out
}

#[test]
fn a_custom_section_is_found_by_its_name() {
    let wanted = custom("psif", b"the contents");
    let before = vec![
        section(1, &[0x00]),
        custom("name", b"names"),
        section(10, &[0x00]),
    ];
    let after = vec![custom("psif2", b"another"), custom("psi", b"a third")];
    let bytes = module(&[before.clone(), vec![wanted.clone()], after.clone()].concat());

    let found = custom_section(&bytes, "psif").unwrap().unwrap();
    assert_eq!(found.contents, b"the contents");
    assert_eq!(&bytes[found.range.clone()], wanted.as_slice());

    let without = join(&[&bytes[..found.range.start], &bytes[found.range.end..]]);
    assert_eq!(without, module(&[before, after].concat()));
    assert_eq!(custom_section(&without, "psif"), Ok(None));
    assert_eq!(
        custom_section(&without, "psi").unwrap().unwrap().contents,
        b"a third"
    );

    assert_eq!(custom_section(&HEADER, "psif"), Ok(None));
    let empty = module(&[custom("psif", b"")]);
    assert_eq!(
        custom_section(&empty, "psif").unwrap().unwrap().contents,
        b""
    );

    let long = vec![0xa5u8; 300];
    let bytes = module(&[custom("psif", &long)]);
    assert_eq!(
        custom_section(&bytes, "psif").unwrap().unwrap().contents,
        long.as_slice()
    );
}

#[test]
fn two_sections_of_the_name_are_refused() {
    let one = custom("psif", b"one");
    let two = custom("psif", b"two");
    let other = custom("other", b"x");
    assert!(custom_section(&module(&[one.clone(), other.clone()]), "psif").is_ok());
    for sections in [
        vec![one.clone(), two.clone()],
        vec![one.clone(), other.clone(), two.clone()],
        vec![one.clone(), one.clone()],
    ] {
        let error = custom_section(&module(&sections), "psif").unwrap_err();
        assert_eq!(
            error,
            ModuleError::TwoSections {
                name: "psif".to_string()
            }
        );
        assert_eq!(
            error.to_string(),
            "the module has more than one custom section named psif"
        );
    }
    assert!(custom_section(&module(&[one.clone(), two]), "other")
        .unwrap()
        .is_none());
}

#[test]
fn every_number_of_a_module_is_bounded() {
    let with_size = |size: &[u8], body: &[u8]| join(&[&HEADER, &[1], size, body]);
    let at = HEADER.len() + 1;

    assert_eq!(
        custom_section(&with_size(&[0x83, 0x80, 0x00], &[1, 2, 3]), "psif"),
        Ok(None)
    );
    assert_eq!(
        custom_section(&with_size(&[0x83, 0x80, 0x80, 0x80, 0x00], &[1, 2, 3]), "psif"),
        Ok(None)
    );
    for size in [
        &[0x80, 0x80, 0x80, 0x80, 0x80, 0x00][..],
        &[0x80, 0x80, 0x80, 0x80, 0x10][..],
        &[0xff, 0xff, 0xff, 0xff, 0x7f][..],
        &[0x80][..],
        &[0x80, 0x80, 0x80, 0x80][..],
        &[][..],
    ] {
        assert_eq!(
            custom_section(&with_size(size, &[]), "psif"),
            Err(ModuleError::Number { at }),
            "{size:02x?}"
        );
    }
    assert_eq!(
        custom_section(&with_size(&[0xff, 0xff, 0xff, 0xff, 0x0f], &[1, 2]), "psif"),
        Err(ModuleError::SectionCutShort {
            at: HEADER.len(),
            said: 0xffff_ffff,
            has: 2
        })
    );
    assert_eq!(
        custom_section(&with_size(&[0x03], &[1, 2]), "psif"),
        Err(ModuleError::SectionCutShort {
            at: HEADER.len(),
            said: 3,
            has: 2
        })
    );

    let cut = module(&[section(1, &[0x00]), custom("psif", b"contents")]);
    assert!(custom_section(&cut, "psif").is_ok());
    assert_eq!(
        custom_section(&cut[..cut.len() - 1], "psif"),
        Err(ModuleError::SectionCutShort {
            at: HEADER.len() + 3,
            said: 13,
            has: 12
        })
    );
}

#[test]
fn the_name_of_a_custom_section_is_inside_it() {
    let at = HEADER.len();
    for body in [
        &[][..],
        &[0x05, b'p', b's', b'i', b'f'][..],
        &[0x80][..],
        &[0x80, 0x80, 0x80, 0x80, 0x80, 0x00][..],
        &[0xff, 0xff, 0xff, 0xff, 0x0f, b'p'][..],
    ] {
        let bytes = module(&[section(0, body), custom("psif", b"after")]);
        assert_eq!(
            custom_section(&bytes, "psif"),
            Err(ModuleError::NameCutShort { at }),
            "{body:02x?}"
        );
    }
    let exact = module(&[section(0, &[0x04, b'p', b's', b'i', b'f'])]);
    assert_eq!(
        custom_section(&exact, "psif").unwrap().unwrap().contents,
        b""
    );
}

#[test]
fn bytes_that_are_not_a_module_are_refused() {
    for bytes in [
        &b""[..],
        &b"\0asm"[..],
        &b"\0asm\x01\0\0"[..],
        &b"\0asm\x02\0\0\0"[..],
        &b"\0asm\x0d\0\x01\0"[..],
        &b"\x7fELF\x01\0\0\0"[..],
        PINNED,
    ] {
        assert_eq!(
            custom_section(bytes, "psif"),
            Err(ModuleError::NotAModule),
            "{bytes:02x?}"
        );
    }
    assert_eq!(
        ModuleError::NotAModule.to_string(),
        "the bytes do not begin as a wasm module of version 1"
    );
}
