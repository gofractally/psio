//! Bytes a wasm module carries outside its memory, as one frame in a custom
//! section.
//!
//! The twin of `cpp/include/psio/wasm_section.hpp`: the frame, the names
//! taken and every refusal are the same in both, and
//! `conformance/wasm-section-frame.bin` holds the frame both test suites
//! read.
//!
//! The contents of a section are one frame and nothing else:
//!
//! ```text
//! FRAME_MAGIC   16 bytes
//! size          u32, little-endian: the number of bytes that follow
//! bytes
//! ```
//!
//! [`wasm_section!`](crate::wasm_section!) places bytes in a section from
//! the compiler, [`unframed`] takes a section only if it is exactly one
//! frame, and [`custom_section`] finds a section in a module's bytes.

use core::fmt;
use core::ops::Range;

pub const FRAME_MAGIC: [u8; 16] = [
    0x7f, b'p', b's', b'i', b'o', b'.', b's', b'e', b'c', b't', b'i', b'o', b'n', 0xc3, 0x28, 0x01,
];

/// The magic and the size: what a frame has before its bytes.
pub const FRAME_HEAD_SIZE: usize = FRAME_MAGIC.len() + 4;

pub const MAX_NAME_SIZE: usize = 128;

const fn same(a: &[u8], b: &[u8]) -> bool {
    if a.len() != b.len() {
        return false;
    }
    let mut at = 0;
    while at < a.len() {
        if a[at] != b[at] {
            return false;
        }
        at += 1;
    }
    true
}

const fn begins_with(bytes: &[u8], prefix: &[u8]) -> bool {
    if bytes.len() < prefix.len() {
        return false;
    }
    let mut at = 0;
    while at < prefix.len() {
        if bytes[at] != prefix[at] {
            return false;
        }
        at += 1;
    }
    true
}

/// Whether the toolchain owns the section name: the compiler and the
/// linker write sections of these names themselves, and the linker reads
/// them.
pub const fn name_reserved(name: &str) -> bool {
    const OWNED: [&str; 9] = [
        "name",
        "linking",
        "producers",
        "target_features",
        "dylink",
        "dylink.0",
        ".llvmbc",
        ".llvmcmd",
        "build_id",
    ];
    let name = name.as_bytes();
    let mut at = 0;
    while at < OWNED.len() {
        if same(name, OWNED[at].as_bytes()) {
            return true;
        }
        at += 1;
    }
    begins_with(name, b"reloc.") || begins_with(name, b".debug_")
}

/// Whether [`wasm_section!`](crate::wasm_section!) takes the section name:
/// printable ASCII without a space, a quote or a backslash, of at most
/// [`MAX_NAME_SIZE`] characters, and not a name the toolchain owns.
pub const fn name_ok(name: &str) -> bool {
    let bytes = name.as_bytes();
    if bytes.is_empty() || bytes.len() > MAX_NAME_SIZE {
        return false;
    }
    let mut at = 0;
    while at < bytes.len() {
        let c = bytes[at];
        if c < 0x21 || c > 0x7e || c == b'"' || c == b'\\' {
            return false;
        }
        at += 1;
    }
    !name_reserved(name)
}

/// Stops the compilation, in a constant, at a section name that cannot be
/// used.
pub const fn require_name(name: &str) {
    assert!(
        !name_reserved(name),
        "the section name belongs to the toolchain"
    );
    assert!(name_ok(name), "the section name is not usable");
}

const fn frame_head(size: usize) -> [u8; FRAME_HEAD_SIZE] {
    assert!(
        size <= u32::MAX as usize,
        "the section's bytes do not fit a frame"
    );
    let mut head = [0u8; FRAME_HEAD_SIZE];
    let mut at = 0;
    while at < FRAME_MAGIC.len() {
        head[at] = FRAME_MAGIC[at];
        at += 1;
    }
    let size = (size as u32).to_le_bytes();
    let mut byte = 0;
    while byte < size.len() {
        head[at + byte] = size[byte];
        byte += 1;
    }
    head
}

/// `bytes` as the one frame of a section.
///
/// Panics when there are more bytes than a frame's size can say.
pub fn framed(bytes: &[u8]) -> Vec<u8> {
    let mut out = Vec::with_capacity(FRAME_HEAD_SIZE + bytes.len());
    out.extend_from_slice(&frame_head(bytes.len()));
    out.extend_from_slice(bytes);
    out
}

/// `bytes` as the one frame of a section, in a constant: `FRAMED` is
/// `FRAME_HEAD_SIZE + bytes.len()`.
///
/// ```
/// use psio::wasm_section::{framed, framed_array, FRAME_HEAD_SIZE};
///
/// const BYTES: &[u8] = b"contents";
/// static SECTION: [u8; FRAME_HEAD_SIZE + BYTES.len()] = framed_array(BYTES);
/// assert_eq!(SECTION.to_vec(), framed(BYTES));
/// ```
pub const fn framed_array<const FRAMED: usize>(bytes: &[u8]) -> [u8; FRAMED] {
    let head = frame_head(bytes.len());
    assert!(
        FRAMED == FRAME_HEAD_SIZE + bytes.len(),
        "the array is not the size of the frame"
    );
    let mut out = [0u8; FRAMED];
    let mut at = 0;
    while at < head.len() {
        out[at] = head[at];
        at += 1;
    }
    let mut byte = 0;
    while byte < bytes.len() {
        out[at + byte] = bytes[byte];
        byte += 1;
    }
    out
}

/// Why [`unframed`] does not take a section.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum FrameError {
    /// Fewer bytes than a frame's magic and size.
    TooShort { section: usize },
    /// The section does not begin with [`FRAME_MAGIC`].
    OtherMagic,
    /// The frame says more bytes follow than the section has.
    CutShort { said: usize, has: usize },
    /// A second frame follows the first: the section was declared more
    /// than once, and the linker joined the declarations.
    SecondFrame,
    /// Bytes after the frame that are not a second frame.
    BytesAfter { said: usize, has: usize },
}

impl fmt::Display for FrameError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            FrameError::TooShort { section } => write!(
                f,
                "the section is {section} bytes: too short to be a frame, whose magic and size \
                 are {FRAME_HEAD_SIZE}"
            ),
            FrameError::OtherMagic => {
                f.write_str("the section does not begin with the frame's magic")
            }
            FrameError::CutShort { said, has } => write!(
                f,
                "the frame says {said} bytes follow and the section has {has}: it is cut short"
            ),
            FrameError::SecondFrame => f.write_str(
                "a second frame follows the first: the section was declared more than once in \
                 the program, and the linker joined the declarations",
            ),
            FrameError::BytesAfter { said, has } => write!(
                f,
                "the frame says {said} bytes follow and the section has {has}: there are bytes \
                 after the frame"
            ),
        }
    }
}

impl std::error::Error for FrameError {}

/// The bytes of a section that is exactly one frame, as a view into
/// `section`; otherwise why it is not taken.
pub fn unframed(section: &[u8]) -> Result<&[u8], FrameError> {
    if section.len() < FRAME_HEAD_SIZE {
        return Err(FrameError::TooShort {
            section: section.len(),
        });
    }
    if !begins_with(section, &FRAME_MAGIC) {
        return Err(FrameError::OtherMagic);
    }
    let mut size = [0u8; 4];
    size.copy_from_slice(&section[FRAME_MAGIC.len()..FRAME_HEAD_SIZE]);
    let said = u32::from_le_bytes(size) as usize;
    let bytes = &section[FRAME_HEAD_SIZE..];
    let has = bytes.len();
    if said > has {
        return Err(FrameError::CutShort { said, has });
    }
    if said < has {
        if begins_with(&bytes[said..], &FRAME_MAGIC) {
            return Err(FrameError::SecondFrame);
        }
        return Err(FrameError::BytesAfter { said, has });
    }
    Ok(bytes)
}

/// A custom section found in a module.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct CustomSection<'a> {
    /// What the section holds after its name.
    pub contents: &'a [u8],
    /// Where the whole section is in the module: its id, its size, its
    /// name and its contents.
    pub range: Range<usize>,
}

/// Why [`custom_section`] does not read a module.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum ModuleError {
    /// The bytes do not begin as a wasm module of version 1.
    NotAModule,
    /// The module ends inside a number, or the number is longer than five
    /// bytes or does not fit 32 bits.
    Number { at: usize },
    /// A section says it is longer than what is left of the module.
    SectionCutShort { at: usize, said: usize, has: usize },
    /// A custom section whose name is longer than the section.
    NameCutShort { at: usize },
    /// More than one custom section has the name asked for.
    TwoSections { name: String },
}

impl fmt::Display for ModuleError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            ModuleError::NotAModule => {
                f.write_str("the bytes do not begin as a wasm module of version 1")
            }
            ModuleError::Number { at } => write!(
                f,
                "the number at byte {at} of the module is cut short, longer than five bytes or \
                 more than 32 bits"
            ),
            ModuleError::SectionCutShort { at, said, has } => write!(
                f,
                "the section at byte {at} of the module says it is {said} bytes and the module \
                 has {has} left: it is cut short"
            ),
            ModuleError::NameCutShort { at } => write!(
                f,
                "the custom section at byte {at} of the module has a name longer than the section"
            ),
            ModuleError::TwoSections { name } => {
                write!(f, "the module has more than one custom section named {name}")
            }
        }
    }
}

impl std::error::Error for ModuleError {}

/// The unsigned 32-bit LEB128 number of `module` at `at`, and where what
/// follows it begins.
fn number(module: &[u8], at: usize) -> Result<(usize, usize), ModuleError> {
    let mut value: u32 = 0;
    for index in 0..5 {
        let Some(&byte) = module.get(at + index) else {
            return Err(ModuleError::Number { at });
        };
        if index == 4 && byte > 0x0f {
            return Err(ModuleError::Number { at });
        }
        value |= u32::from(byte & 0x7f) << (7 * index);
        if byte < 0x80 {
            return Ok((value as usize, at + index + 1));
        }
    }
    Err(ModuleError::Number { at })
}

/// The custom section named `name` of a wasm module, or `None` when the
/// module has none. Every section of the module is walked: a module that
/// is cut short anywhere is refused, and so is one with two sections of
/// that name.
pub fn custom_section<'a>(
    module: &'a [u8],
    name: &str,
) -> Result<Option<CustomSection<'a>>, ModuleError> {
    const HEADER: [u8; 8] = [0x00, b'a', b's', b'm', 0x01, 0x00, 0x00, 0x00];
    if !begins_with(module, &HEADER) {
        return Err(ModuleError::NotAModule);
    }
    let mut found = None;
    let mut at = HEADER.len();
    while at < module.len() {
        let id = module[at];
        let (said, body) = number(module, at + 1)?;
        let has = module.len() - body;
        if said > has {
            return Err(ModuleError::SectionCutShort { at, said, has });
        }
        let end = body + said;
        if id == 0 {
            let section = &module[..end];
            let (name_size, name_at) =
                number(section, body).map_err(|_| ModuleError::NameCutShort { at })?;
            if name_size > end - name_at {
                return Err(ModuleError::NameCutShort { at });
            }
            let contents = name_at + name_size;
            if &module[name_at..contents] == name.as_bytes() {
                if found.is_some() {
                    return Err(ModuleError::TwoSections {
                        name: name.to_string(),
                    });
                }
                found = Some(CustomSection {
                    contents: &module[contents..end],
                    range: at..end,
                });
            }
        }
        at = end;
    }
    Ok(found)
}

/// The custom section `NAME` (a string literal) of the program being
/// compiled, holding `BYTES` (a constant `&[u8]`) as one frame. Once in a
/// program: a linker joins the declarations of one name, and [`unframed`]
/// refuses what it made.
///
/// On a wasm target the bytes are in the module file and in no memory of
/// the module. On any other target nothing is placed, and the name and the
/// bytes are checked as they would be.
///
/// ```
/// psio::wasm_section!("psio.example", b"bytes a constant expression made");
/// ```
///
/// A name the toolchain owns is refused by the compiler:
///
/// ```compile_fail
/// psio::wasm_section!("producers", b"bytes");
/// ```
///
/// and so is one that is not a name at all:
///
/// ```compile_fail
/// psio::wasm_section!("two words", b"bytes");
/// ```
///
/// [`unframed`]: crate::wasm_section::unframed
#[macro_export]
macro_rules! wasm_section {
    ($name:literal, $bytes:expr $(,)?) => {
        const _: () = {
            const BYTES: &[u8] = $bytes;
            const _: () = $crate::wasm_section::require_name($name);
            #[cfg(target_family = "wasm")]
            #[link_section = $name]
            #[allow(dead_code)]
            static SECTION: [u8; $crate::wasm_section::FRAME_HEAD_SIZE + BYTES.len()] =
                $crate::wasm_section::framed_array(BYTES);
            #[cfg(not(target_family = "wasm"))]
            const _: [u8; $crate::wasm_section::FRAME_HEAD_SIZE + BYTES.len()] =
                $crate::wasm_section::framed_array(BYTES);
        };
    };
}
