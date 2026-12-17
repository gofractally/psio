//! A parser for GraphQL *executable documents* (operations and fragments),
//! following the GraphQL October 2021 specification.
//!
//! The parser makes one pass over the text, lexing on demand with a single
//! token of lookahead. It never panics and its recursion is bounded: selection
//! sets, list / object values and list types nest at most [`MAX_DEPTH`] deep,
//! and anything deeper is a [`ParseError`]. Type-system definitions (`type`,
//! `schema`, `extend`, ...) are not part of an executable document and are
//! reported as an error by [`parse`]; [`parse_schema`] reads a document of
//! those (the schema definition language) with the same lexer.
//!
//! Only the grammar is checked here. Rules that need the whole document or a
//! schema (unique names, defined fragments, argument types, ...) belong to
//! validation.

/// The deepest nesting accepted for selection sets, for list / object values,
/// and for list types.
const MAX_DEPTH: usize = 64;

/// A position in the source text. Both numbers are 1-based; `column` counts
/// Unicode scalar values.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub struct Pos {
    pub line: u32,
    pub column: u32,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ParseError {
    pub message: String,
    pub pos: Pos,
}

#[derive(Debug, Clone, PartialEq)]
pub struct Document {
    pub operations: Vec<Operation>,
    pub fragments: Vec<Fragment>,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum OperationKind {
    Query,
    Mutation,
    Subscription,
}

#[derive(Debug, Clone, PartialEq)]
pub struct Operation {
    pub kind: OperationKind,
    pub name: Option<String>,
    pub variables: Vec<VariableDef>,
    pub directives: Vec<Directive>,
    pub selection: Vec<Selection>,
    pub pos: Pos,
}

#[derive(Debug, Clone, PartialEq)]
pub struct VariableDef {
    pub name: String,
    pub ty: TypeExpr,
    pub default: Option<Value>,
    pub pos: Pos,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum TypeExpr {
    Named(String),
    List(Box<TypeExpr>),
    NonNull(Box<TypeExpr>),
}

#[derive(Debug, Clone, PartialEq)]
pub struct Fragment {
    pub name: String,
    pub type_condition: String,
    pub directives: Vec<Directive>,
    pub selection: Vec<Selection>,
    pub pos: Pos,
}

#[derive(Debug, Clone, PartialEq)]
pub enum Selection {
    Field(Field),
    FragmentSpread {
        name: String,
        directives: Vec<Directive>,
        pos: Pos,
    },
    InlineFragment {
        type_condition: Option<String>,
        directives: Vec<Directive>,
        selection: Vec<Selection>,
        pos: Pos,
    },
}

#[derive(Debug, Clone, PartialEq)]
pub struct Field {
    pub alias: Option<String>,
    pub name: String,
    pub arguments: Vec<(String, Value)>,
    pub directives: Vec<Directive>,
    /// Empty for a leaf.
    pub selection: Vec<Selection>,
    /// The position of the field's first token (the alias if there is one).
    pub pos: Pos,
}

#[derive(Debug, Clone, PartialEq)]
pub struct Directive {
    pub name: String,
    pub arguments: Vec<(String, Value)>,
    pub pos: Pos,
}

#[derive(Debug, Clone, PartialEq)]
pub enum Value {
    /// The name without the `$`.
    Variable(String),
    /// The token text, e.g. `-12`.
    Int(String),
    /// The token text, e.g. `1.5e3`.
    Float(String),
    /// The unescaped contents (for a block string: after the spec's
    /// BlockStringValue algorithm).
    String(String),
    Boolean(bool),
    Null,
    Enum(String),
    List(Vec<Value>),
    Object(Vec<(String, Value)>),
}

/// Parses an executable document: one or more operations and fragment
/// definitions.
pub fn parse(text: &str) -> Result<Document, ParseError> {
    let mut parser = Parser::new(text)?;
    let mut doc = Document {
        operations: Vec::new(),
        fragments: Vec::new(),
    };
    loop {
        parser.definition(&mut doc)?;
        if parser.tok == Tok::Eof {
            return Ok(doc);
        }
    }
}

// ---------------------------------------------------------------------------
// Lexer
// ---------------------------------------------------------------------------

#[derive(Debug, Clone, PartialEq)]
enum Tok<'a> {
    Eof,
    Bang,
    Dollar,
    Amp,
    LParen,
    RParen,
    Spread,
    Colon,
    Eq,
    At,
    LBracket,
    RBracket,
    LBrace,
    Pipe,
    RBrace,
    Name(&'a str),
    Int(&'a str),
    Float(&'a str),
    Str(String),
}

impl Tok<'_> {
    fn describe(&self) -> String {
        let s = match self {
            Tok::Eof => "end of document",
            Tok::Bang => "'!'",
            Tok::Dollar => "'$'",
            Tok::Amp => "'&'",
            Tok::LParen => "'('",
            Tok::RParen => "')'",
            Tok::Spread => "'...'",
            Tok::Colon => "':'",
            Tok::Eq => "'='",
            Tok::At => "'@'",
            Tok::LBracket => "'['",
            Tok::RBracket => "']'",
            Tok::LBrace => "'{'",
            Tok::Pipe => "'|'",
            Tok::RBrace => "'}'",
            Tok::Name(n) => return format!("name \"{}\"", n),
            Tok::Int(n) | Tok::Float(n) => return format!("number {}", n),
            Tok::Str(_) => "a string",
        };
        s.to_string()
    }
}

fn error(message: String, pos: Pos) -> ParseError {
    ParseError { message, pos }
}

fn is_name_start(b: u8) -> bool {
    b == b'_' || b.is_ascii_alphabetic()
}

fn is_name_continue(b: u8) -> bool {
    b == b'_' || b.is_ascii_alphanumeric()
}

fn hex_value(b: u8) -> Option<u32> {
    match b {
        b'0'..=b'9' => Some((b - b'0') as u32),
        b'a'..=b'f' => Some((b - b'a') as u32 + 10),
        b'A'..=b'F' => Some((b - b'A') as u32 + 10),
        _ => None,
    }
}

/// The spec's BlockStringValue, for raw text whose line terminators are
/// already `\n`.
fn block_string_value(raw: &str) -> String {
    fn indent(line: &str) -> usize {
        line.bytes().take_while(|&b| b == b' ' || b == b'\t').count()
    }
    // A blank line is one that is all indentation.
    let mut common: Option<usize> = None;
    let mut first: Option<usize> = None;
    let mut last = 0;
    for (idx, line) in raw.split('\n').enumerate() {
        let n = indent(line);
        if n == line.len() {
            continue;
        }
        if first.is_none() {
            first = Some(idx);
        }
        last = idx;
        if idx > 0 && common.map_or(true, |c| n < c) {
            common = Some(n);
        }
    }
    let first = match first {
        Some(first) => first,
        None => return String::new(),
    };
    let common = common.unwrap_or(0);
    let mut out = String::with_capacity(raw.len());
    for (idx, line) in raw.split('\n').enumerate() {
        if idx < first {
            continue;
        }
        if idx > last {
            break;
        }
        if idx > first {
            out.push('\n');
        }
        // Indentation is ASCII, so the cut is on a character boundary.
        let cut = if idx == 0 { 0 } else { common.min(indent(line)) };
        out.push_str(line.get(cut..).unwrap_or(line));
    }
    out
}

struct Lexer<'a> {
    src: &'a str,
    bytes: &'a [u8],
    /// Byte offset of the next unread character; always a char boundary.
    i: usize,
    line: u32,
    col: u32,
}

impl<'a> Lexer<'a> {
    fn new(src: &'a str) -> Self {
        Lexer {
            src,
            bytes: src.as_bytes(),
            i: 0,
            line: 1,
            col: 1,
        }
    }

    fn pos(&self) -> Pos {
        Pos {
            line: self.line,
            column: self.col,
        }
    }

    fn peek(&self) -> Option<u8> {
        self.bytes.get(self.i).copied()
    }

    fn peek_at(&self, n: usize) -> Option<u8> {
        self.bytes.get(self.i + n).copied()
    }

    fn rest_starts_with(&self, prefix: &[u8]) -> bool {
        self.bytes
            .get(self.i..)
            .map_or(false, |rest| rest.starts_with(prefix))
    }

    /// Consumes `n` bytes that are ASCII and not line terminators.
    fn step(&mut self, n: usize) {
        self.i += n;
        self.col = self.col.saturating_add(n as u32);
    }

    /// Advances the column over the characters of `bytes[start..i]`, which
    /// have been consumed and hold no line terminator.
    fn count_run(&mut self, start: usize) {
        let chars = self
            .bytes
            .get(start..self.i)
            .map_or(0, |run| run.iter().filter(|&&b| (b & 0xC0) != 0x80).count());
        self.col = self.col.saturating_add(chars as u32);
    }

    fn newline(&mut self) {
        self.line = self.line.saturating_add(1);
        self.col = 1;
    }

    /// Consumes a line terminator (`\n`, `\r` or `\r\n`) at the cursor.
    fn line_terminator(&mut self) {
        if self.peek() == Some(b'\r') && self.peek_at(1) == Some(b'\n') {
            self.i += 2;
        } else {
            self.i += 1;
        }
        self.newline();
    }

    /// A description of the character at the cursor, for error messages.
    fn found(&self) -> String {
        match self.src.get(self.i..).and_then(|rest| rest.chars().next()) {
            Some(c) => format!("{:?}", c),
            None => "end of document".to_string(),
        }
    }

    fn skip_ignored(&mut self) {
        loop {
            match self.peek() {
                Some(b' ') | Some(b'\t') | Some(b',') => self.step(1),
                Some(b'\n') | Some(b'\r') => self.line_terminator(),
                Some(b'#') => {
                    let start = self.i;
                    while let Some(b) = self.peek() {
                        if b == b'\n' || b == b'\r' {
                            break;
                        }
                        self.i += 1;
                    }
                    self.count_run(start);
                }
                // U+FEFF, the byte order mark.
                Some(0xEF) if self.rest_starts_with(&[0xEF, 0xBB, 0xBF]) => {
                    self.i += 3;
                    self.col = self.col.saturating_add(1);
                }
                _ => return,
            }
        }
    }

    fn next(&mut self) -> Result<(Tok<'a>, Pos), ParseError> {
        self.skip_ignored();
        let pos = self.pos();
        let b = match self.peek() {
            Some(b) => b,
            None => return Ok((Tok::Eof, pos)),
        };
        let punct = match b {
            b'!' => Some(Tok::Bang),
            b'$' => Some(Tok::Dollar),
            b'&' => Some(Tok::Amp),
            b'(' => Some(Tok::LParen),
            b')' => Some(Tok::RParen),
            b':' => Some(Tok::Colon),
            b'=' => Some(Tok::Eq),
            b'@' => Some(Tok::At),
            b'[' => Some(Tok::LBracket),
            b']' => Some(Tok::RBracket),
            b'{' => Some(Tok::LBrace),
            b'|' => Some(Tok::Pipe),
            b'}' => Some(Tok::RBrace),
            _ => None,
        };
        if let Some(tok) = punct {
            self.step(1);
            return Ok((tok, pos));
        }
        let tok = match b {
            b'.' => {
                if !self.rest_starts_with(b"...") {
                    return Err(error("expected '...', found a lone '.'".to_string(), pos));
                }
                self.step(3);
                Tok::Spread
            }
            b'"' => self.string(pos)?,
            b'-' | b'0'..=b'9' => self.number()?,
            _ if is_name_start(b) => {
                let start = self.i;
                while self.peek().map_or(false, is_name_continue) {
                    self.step(1);
                }
                Tok::Name(self.src.get(start..self.i).unwrap_or(""))
            }
            _ => {
                return Err(error(
                    format!("unexpected character {}", self.found()),
                    pos,
                ))
            }
        };
        Ok((tok, pos))
    }

    fn digits(&mut self) -> Result<(), ParseError> {
        if !self.peek().map_or(false, |b| b.is_ascii_digit()) {
            return Err(error(
                format!("invalid number: expected a digit, found {}", self.found()),
                self.pos(),
            ));
        }
        while self.peek().map_or(false, |b| b.is_ascii_digit()) {
            self.step(1);
        }
        Ok(())
    }

    fn number(&mut self) -> Result<Tok<'a>, ParseError> {
        let start = self.i;
        let mut float = false;
        if self.peek() == Some(b'-') {
            self.step(1);
        }
        if self.peek() == Some(b'0') {
            self.step(1);
            if self.peek().map_or(false, |b| b.is_ascii_digit()) {
                return Err(error(
                    format!(
                        "invalid number: a leading zero is not allowed, found {} after '0'",
                        self.found()
                    ),
                    self.pos(),
                ));
            }
        } else {
            self.digits()?;
        }
        if self.peek() == Some(b'.') {
            float = true;
            self.step(1);
            self.digits()?;
        }
        if let Some(b'e') | Some(b'E') = self.peek() {
            float = true;
            self.step(1);
            if let Some(b'+') | Some(b'-') = self.peek() {
                self.step(1);
            }
            self.digits()?;
        }
        if self.peek().map_or(false, |b| b == b'.' || is_name_start(b)) {
            return Err(error(
                format!(
                    "invalid number: expected the end of the number, found {}",
                    self.found()
                ),
                self.pos(),
            ));
        }
        let text = self.src.get(start..self.i).unwrap_or("");
        Ok(if float { Tok::Float(text) } else { Tok::Int(text) })
    }

    /// Consumes bytes up to the next `"`, `\`, or control byte (which
    /// includes tab and the line terminators), appending them to `out`.
    fn string_run(&mut self, out: &mut String) {
        let start = self.i;
        while let Some(b) = self.peek() {
            if b == b'"' || b == b'\\' || b < 0x20 {
                break;
            }
            self.i += 1;
        }
        if let Some(run) = self.src.get(start..self.i) {
            out.push_str(run);
        }
        self.count_run(start);
    }

    fn control_character(&self) -> ParseError {
        error(
            format!("invalid control character {} in a string", self.found()),
            self.pos(),
        )
    }

    /// Lexes a string or block string whose opening quote is at the cursor.
    fn string(&mut self, start: Pos) -> Result<Tok<'a>, ParseError> {
        if self.rest_starts_with(b"\"\"\"") {
            self.step(3);
            return self.block_string(start);
        }
        self.step(1);
        let mut out = String::new();
        loop {
            self.string_run(&mut out);
            match self.peek() {
                None | Some(b'\n') | Some(b'\r') => {
                    return Err(error(
                        format!(
                            "unterminated string: expected '\"', found {}",
                            if self.peek().is_none() {
                                "end of document"
                            } else {
                                "end of line"
                            }
                        ),
                        start,
                    ))
                }
                Some(b'"') => {
                    self.step(1);
                    return Ok(Tok::Str(out));
                }
                Some(b'\\') => self.escape(&mut out)?,
                Some(b'\t') => {
                    out.push('\t');
                    self.step(1);
                }
                Some(_) => return Err(self.control_character()),
            }
        }
    }

    /// Lexes the escape sequence whose backslash is at the cursor.
    fn escape(&mut self, out: &mut String) -> Result<(), ParseError> {
        let pos = self.pos();
        let c = match self.peek_at(1) {
            Some(b'"') => '"',
            Some(b'\\') => '\\',
            Some(b'/') => '/',
            Some(b'b') => '\u{8}',
            Some(b'f') => '\u{c}',
            Some(b'n') => '\n',
            Some(b'r') => '\r',
            Some(b't') => '\t',
            Some(b'u') => {
                self.step(2);
                return self.unicode_escape(out, pos);
            }
            _ => {
                self.step(1);
                return Err(error(
                    format!(
                        "invalid escape sequence: expected one of \" \\ / b f n r t u after '\\', found {}",
                        self.found()
                    ),
                    pos,
                ));
            }
        };
        self.step(2);
        out.push(c);
        Ok(())
    }

    fn hex4(&mut self, pos: Pos) -> Result<u32, ParseError> {
        let mut v = 0;
        for _ in 0..4 {
            match self.peek().and_then(hex_value) {
                Some(d) => {
                    v = v * 16 + d;
                    self.step(1);
                }
                None => {
                    return Err(error(
                        format!(
                            "invalid Unicode escape: expected four hex digits after '\\u', found {}",
                            self.found()
                        ),
                        pos,
                    ))
                }
            }
        }
        Ok(v)
    }

    /// Lexes the rest of a `\u` escape; `pos` is where its backslash was.
    fn unicode_escape(&mut self, out: &mut String, pos: Pos) -> Result<(), ParseError> {
        if self.peek() == Some(b'{') {
            self.step(1);
            let mut v: u32 = 0;
            let mut digits = 0usize;
            loop {
                let b = self.peek();
                if b == Some(b'}') && digits > 0 {
                    self.step(1);
                    break;
                }
                match b.and_then(hex_value) {
                    Some(d) => {
                        v = v * 16 + d;
                        if v > 0x10FFFF {
                            return Err(error(
                                "invalid Unicode escape: the code point is beyond U+10FFFF"
                                    .to_string(),
                                pos,
                            ));
                        }
                        digits = digits.saturating_add(1);
                        self.step(1);
                    }
                    None => {
                        return Err(error(
                            format!(
                                "invalid Unicode escape: expected a hex digit{} in '\\u{{...}}', found {}",
                                if digits > 0 { " or '}'" } else { "" },
                                self.found()
                            ),
                            pos,
                        ))
                    }
                }
            }
            return match char::from_u32(v) {
                Some(c) => {
                    out.push(c);
                    Ok(())
                }
                None => Err(error(
                    format!(
                        "invalid Unicode escape: U+{:04X} is a surrogate, not a Unicode scalar value",
                        v
                    ),
                    pos,
                )),
            };
        }
        let hi = self.hex4(pos)?;
        let scalar = if (0xD800..0xDC00).contains(&hi) {
            // A leading surrogate must be followed by a trailing one.
            let mut pair = None;
            if self.peek() == Some(b'\\')
                && self.peek_at(1) == Some(b'u')
                && self.peek_at(2).and_then(hex_value).is_some()
            {
                self.step(2);
                let lo = self.hex4(pos)?;
                if (0xDC00..0xE000).contains(&lo) {
                    pair = Some(0x10000 + ((hi - 0xD800) << 10) + (lo - 0xDC00));
                }
            }
            pair
        } else if (0xDC00..0xE000).contains(&hi) {
            None
        } else {
            Some(hi)
        };
        match scalar.and_then(char::from_u32) {
            Some(c) => {
                out.push(c);
                Ok(())
            }
            None => Err(error(
                format!(
                    "invalid Unicode escape: lone surrogate U+{:04X} (expected a surrogate pair)",
                    hi
                ),
                pos,
            )),
        }
    }

    /// Lexes a block string whose opening `"""` has been consumed.
    fn block_string(&mut self, start: Pos) -> Result<Tok<'a>, ParseError> {
        // The raw text, with every line terminator as '\n'.
        let mut raw = String::new();
        loop {
            self.string_run(&mut raw);
            match self.peek() {
                None => {
                    return Err(error(
                        "unterminated block string: expected '\"\"\"', found end of document"
                            .to_string(),
                        start,
                    ))
                }
                Some(b'"') => {
                    if self.rest_starts_with(b"\"\"\"") {
                        self.step(3);
                        break;
                    }
                    raw.push('"');
                    self.step(1);
                }
                Some(b'\\') => {
                    if self.rest_starts_with(b"\\\"\"\"") {
                        raw.push_str("\"\"\"");
                        self.step(4);
                    } else {
                        raw.push('\\');
                        self.step(1);
                    }
                }
                Some(b'\n') | Some(b'\r') => {
                    raw.push('\n');
                    self.line_terminator();
                }
                Some(b'\t') => {
                    raw.push('\t');
                    self.step(1);
                }
                Some(_) => return Err(self.control_character()),
            }
        }
        Ok(Tok::Str(block_string_value(&raw)))
    }
}

// ---------------------------------------------------------------------------
// Parser
// ---------------------------------------------------------------------------

struct Parser<'a> {
    lex: Lexer<'a>,
    /// The current (not yet consumed) token and where it starts.
    tok: Tok<'a>,
    pos: Pos,
}

impl<'a> Parser<'a> {
    fn new(text: &'a str) -> Result<Self, ParseError> {
        let mut lex = Lexer::new(text);
        let (tok, pos) = lex.next()?;
        Ok(Parser { lex, tok, pos })
    }

    /// Consumes the current token and returns it.
    fn bump(&mut self) -> Result<Tok<'a>, ParseError> {
        let (tok, pos) = self.lex.next()?;
        self.pos = pos;
        Ok(std::mem::replace(&mut self.tok, tok))
    }

    fn unexpected<T>(&self, expected: &str) -> Result<T, ParseError> {
        Err(error(
            format!("expected {}, found {}", expected, self.tok.describe()),
            self.pos,
        ))
    }

    fn eat(&mut self, tok: Tok<'a>) -> Result<bool, ParseError> {
        if self.tok == tok {
            self.bump()?;
            Ok(true)
        } else {
            Ok(false)
        }
    }

    fn expect(&mut self, tok: Tok<'a>, expected: &str) -> Result<(), ParseError> {
        if self.eat(tok)? {
            Ok(())
        } else {
            self.unexpected(expected)
        }
    }

    fn name(&mut self, expected: &str) -> Result<String, ParseError> {
        if let Tok::Name(n) = self.tok {
            self.bump()?;
            Ok(n.to_string())
        } else {
            self.unexpected(expected)
        }
    }

    fn too_deep<T>(&self, what: &str) -> Result<T, ParseError> {
        Err(error(
            format!("{} are nested more than {} deep", what, MAX_DEPTH),
            self.pos,
        ))
    }

    fn definition(&mut self, doc: &mut Document) -> Result<(), ParseError> {
        let pos = self.pos;
        let kind = match self.tok {
            Tok::LBrace => {
                let selection = self.selection_set(1)?;
                doc.operations.push(Operation {
                    kind: OperationKind::Query,
                    name: None,
                    variables: Vec::new(),
                    directives: Vec::new(),
                    selection,
                    pos,
                });
                return Ok(());
            }
            Tok::Name("query") => OperationKind::Query,
            Tok::Name("mutation") => OperationKind::Mutation,
            Tok::Name("subscription") => OperationKind::Subscription,
            Tok::Name("fragment") => {
                let fragment = self.fragment()?;
                doc.fragments.push(fragment);
                return Ok(());
            }
            Tok::Name(
                "schema" | "scalar" | "type" | "interface" | "union" | "enum" | "input"
                | "directive" | "extend",
            )
            | Tok::Str(_) => {
                return Err(error(
                    format!(
                        "type-system definitions are not supported in an executable document: \
                         expected query, mutation, subscription, fragment or '{{', found {}",
                        self.tok.describe()
                    ),
                    pos,
                ))
            }
            _ => {
                return self.unexpected(
                    "an operation or fragment definition (query, mutation, subscription, \
                     fragment or '{')",
                )
            }
        };
        self.bump()?;
        let name = match self.tok {
            Tok::Name(n) => {
                self.bump()?;
                Some(n.to_string())
            }
            _ => None,
        };
        let variables = if self.tok == Tok::LParen {
            self.variable_defs()?
        } else {
            Vec::new()
        };
        let directives = self.directives(false)?;
        let selection = self.selection_set(1)?;
        doc.operations.push(Operation {
            kind,
            name,
            variables,
            directives,
            selection,
            pos,
        });
        Ok(())
    }

    /// Parses a fragment definition; the current token is `fragment`.
    fn fragment(&mut self) -> Result<Fragment, ParseError> {
        let pos = self.pos;
        self.bump()?;
        if self.tok == Tok::Name("on") {
            return self.unexpected("a fragment name ('on' is not a valid fragment name)");
        }
        let name = self.name("a fragment name")?;
        self.expect(Tok::Name("on"), "'on' and a type condition")?;
        let type_condition = self.name("a type name after 'on'")?;
        let directives = self.directives(false)?;
        let selection = self.selection_set(1)?;
        Ok(Fragment {
            name,
            type_condition,
            directives,
            selection,
            pos,
        })
    }

    /// Parses `( $name: Type = default @directive ... )`; the current token
    /// is `(`.
    fn variable_defs(&mut self) -> Result<Vec<VariableDef>, ParseError> {
        self.bump()?;
        let mut defs = Vec::new();
        loop {
            let pos = self.pos;
            self.expect(Tok::Dollar, "a variable definition ('$name: Type')")?;
            let name = self.name("a variable name after '$'")?;
            self.expect(Tok::Colon, "':' and the variable's type")?;
            let ty = self.type_expr()?;
            let default = if self.eat(Tok::Eq)? {
                Some(self.value(true, 1)?)
            } else {
                None
            };
            // Directives on a variable definition are parsed and dropped.
            self.directives(true)?;
            defs.push(VariableDef {
                name,
                ty,
                default,
                pos,
            });
            if self.eat(Tok::RParen)? {
                return Ok(defs);
            }
        }
    }

    fn type_expr(&mut self) -> Result<TypeExpr, ParseError> {
        // A type is some '[' , a name, and as many ']', each of the name and
        // the ']' optionally followed by '!': no recursion is needed.
        let mut lists = 0usize;
        while self.tok == Tok::LBracket {
            if lists == MAX_DEPTH {
                return self.too_deep("list types");
            }
            lists += 1;
            self.bump()?;
        }
        let mut ty = TypeExpr::Named(self.name("a type name")?);
        if self.eat(Tok::Bang)? {
            ty = TypeExpr::NonNull(Box::new(ty));
        }
        for _ in 0..lists {
            self.expect(Tok::RBracket, "']'")?;
            ty = TypeExpr::List(Box::new(ty));
            if self.eat(Tok::Bang)? {
                ty = TypeExpr::NonNull(Box::new(ty));
            }
        }
        Ok(ty)
    }

    fn directives(&mut self, is_const: bool) -> Result<Vec<Directive>, ParseError> {
        let mut directives = Vec::new();
        while self.tok == Tok::At {
            let pos = self.pos;
            self.bump()?;
            let name = self.name("a directive name after '@'")?;
            let arguments = self.optional_arguments(is_const)?;
            directives.push(Directive {
                name,
                arguments,
                pos,
            });
        }
        Ok(directives)
    }

    fn optional_arguments(&mut self, is_const: bool) -> Result<Vec<(String, Value)>, ParseError> {
        let mut arguments = Vec::new();
        if !self.eat(Tok::LParen)? {
            return Ok(arguments);
        }
        loop {
            let name = self.name("an argument name")?;
            self.expect(Tok::Colon, "':' and the argument's value")?;
            let value = self.value(is_const, 1)?;
            arguments.push((name, value));
            if self.eat(Tok::RParen)? {
                return Ok(arguments);
            }
        }
    }

    /// Parses `{ selection ... }`. `depth` is the nesting of this set, 1 for
    /// the set of an operation or fragment definition.
    fn selection_set(&mut self, depth: usize) -> Result<Vec<Selection>, ParseError> {
        if self.tok != Tok::LBrace {
            return self.unexpected("'{' and a selection set");
        }
        if depth > MAX_DEPTH {
            return self.too_deep("selection sets");
        }
        self.bump()?;
        let mut selection = Vec::new();
        loop {
            selection.push(self.selection(depth)?);
            if self.eat(Tok::RBrace)? {
                return Ok(selection);
            }
        }
    }

    /// Parses one selection of a set nested `depth` deep.
    fn selection(&mut self, depth: usize) -> Result<Selection, ParseError> {
        let pos = self.pos;
        match self.tok {
            Tok::Name(first) => {
                self.bump()?;
                let (alias, name) = if self.eat(Tok::Colon)? {
                    let name = self.name("a field name after the alias and ':'")?;
                    (Some(first.to_string()), name)
                } else {
                    (None, first.to_string())
                };
                let arguments = self.optional_arguments(false)?;
                let directives = self.directives(false)?;
                let selection = if self.tok == Tok::LBrace {
                    self.selection_set(depth + 1)?
                } else {
                    Vec::new()
                };
                Ok(Selection::Field(Field {
                    alias,
                    name,
                    arguments,
                    directives,
                    selection,
                    pos,
                }))
            }
            Tok::Spread => {
                self.bump()?;
                let type_condition = match self.tok {
                    Tok::Name("on") => {
                        self.bump()?;
                        Some(self.name("a type name after 'on'")?)
                    }
                    Tok::Name(name) => {
                        self.bump()?;
                        let directives = self.directives(false)?;
                        return Ok(Selection::FragmentSpread {
                            name: name.to_string(),
                            directives,
                            pos,
                        });
                    }
                    Tok::At | Tok::LBrace => None,
                    _ => {
                        return self
                            .unexpected("a fragment name, 'on', a directive or '{' after '...'")
                    }
                };
                let directives = self.directives(false)?;
                let selection = self.selection_set(depth + 1)?;
                Ok(Selection::InlineFragment {
                    type_condition,
                    directives,
                    selection,
                    pos,
                })
            }
            _ => self.unexpected("a selection (a field name or '...')"),
        }
    }

    /// Parses a value. `depth` is the nesting of this value, 1 for the value
    /// of an argument or a default. Variables are refused when `is_const`.
    fn value(&mut self, is_const: bool, depth: usize) -> Result<Value, ParseError> {
        match self.tok {
            Tok::Dollar => {
                if is_const {
                    return Err(error(
                        "expected a constant value, found '$': variables are not allowed in a \
                         variable's default value or directives"
                            .to_string(),
                        self.pos,
                    ));
                }
                self.bump()?;
                Ok(Value::Variable(self.name("a variable name after '$'")?))
            }
            Tok::Int(text) => {
                self.bump()?;
                Ok(Value::Int(text.to_string()))
            }
            Tok::Float(text) => {
                self.bump()?;
                Ok(Value::Float(text.to_string()))
            }
            Tok::Str(_) => match self.bump()? {
                Tok::Str(s) => Ok(Value::String(s)),
                _ => Ok(Value::Null),
            },
            Tok::Name(name) => {
                self.bump()?;
                Ok(match name {
                    "true" => Value::Boolean(true),
                    "false" => Value::Boolean(false),
                    "null" => Value::Null,
                    _ => Value::Enum(name.to_string()),
                })
            }
            Tok::LBracket => {
                if depth > MAX_DEPTH {
                    return self.too_deep("list and object values");
                }
                self.bump()?;
                let mut items = Vec::new();
                while !self.eat(Tok::RBracket)? {
                    items.push(self.value(is_const, depth + 1)?);
                }
                Ok(Value::List(items))
            }
            Tok::LBrace => {
                if depth > MAX_DEPTH {
                    return self.too_deep("list and object values");
                }
                self.bump()?;
                let mut fields = Vec::new();
                while !self.eat(Tok::RBrace)? {
                    let name = self.name("an object field name or '}'")?;
                    self.expect(Tok::Colon, "':' and the object field's value")?;
                    fields.push((name, self.value(is_const, depth + 1)?));
                }
                Ok(Value::Object(fields))
            }
            _ => self.unexpected("a value"),
        }
    }
}

// ---------------------------------------------------------------------------
// Type-system documents (SDL)
// ---------------------------------------------------------------------------

/// What a definition of a type-system document defines.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum TypeKind {
    /// `schema { query: .. }`: its fields are the operations, named
    /// `query`, `mutation` and `subscription`, each of its root type.
    Schema,
    Scalar,
    /// `type`.
    Object,
    Interface,
    Union,
    Enum,
    /// `input`.
    Input,
}

/// An argument of a field, or a field of an input object.
#[derive(Debug, Clone, PartialEq)]
pub struct InputValueDefinition {
    pub description: Option<String>,
    pub name: String,
    pub ty: TypeExpr,
    pub default: Option<Value>,
    pub directives: Vec<Directive>,
    pub pos: Pos,
}

/// A field of an object or an interface, an operation of a `schema`
/// block, a field of an input object, or a value of an enum (`ty` is
/// `None` for that one only).
#[derive(Debug, Clone, PartialEq)]
pub struct FieldDefinition {
    pub description: Option<String>,
    pub name: String,
    pub arguments: Vec<InputValueDefinition>,
    pub ty: Option<TypeExpr>,
    pub default: Option<Value>,
    pub directives: Vec<Directive>,
    pub pos: Pos,
}

#[derive(Debug, Clone, PartialEq)]
pub struct TypeDefinition {
    pub kind: TypeKind,
    pub description: Option<String>,
    /// Empty for a `schema` block.
    pub name: String,
    /// What an object or an interface `implements`.
    pub interfaces: Vec<String>,
    pub directives: Vec<Directive>,
    /// See [`FieldDefinition`].
    pub fields: Vec<FieldDefinition>,
    /// The member types of a union.
    pub members: Vec<String>,
    pub pos: Pos,
}

#[derive(Debug, Clone, PartialEq)]
pub struct SchemaDocument {
    pub definitions: Vec<TypeDefinition>,
}

/// Parses a type-system document: the schema definition language, as
/// [`to_sdl`](super::to_sdl) writes it and as the specification has it for
/// `schema`, `scalar`, `type`, `interface`, `union`, `enum` and `input`
/// definitions, each with its description and directives. `extend` and
/// `directive` definitions are not read and are an error, as is an
/// operation or a fragment.
///
/// Like [`parse`], this checks the grammar only, never panics, and is not
/// recursive beyond the nesting of values and list types, which is bounded.
pub fn parse_schema(text: &str) -> Result<SchemaDocument, ParseError> {
    let mut parser = Parser::new(text)?;
    let mut definitions = Vec::new();
    while parser.tok != Tok::Eof {
        definitions.push(parser.type_definition()?);
    }
    Ok(SchemaDocument { definitions })
}

impl<'a> Parser<'a> {
    /// A description, when the current token is a string.
    fn description(&mut self) -> Result<Option<String>, ParseError> {
        if !matches!(self.tok, Tok::Str(_)) {
            return Ok(None);
        }
        match self.bump()? {
            Tok::Str(text) => Ok(Some(text)),
            _ => Ok(None),
        }
    }

    fn type_definition(&mut self) -> Result<TypeDefinition, ParseError> {
        let description = self.description()?;
        let pos = self.pos;
        let kind = match self.tok {
            Tok::Name("schema") => TypeKind::Schema,
            Tok::Name("scalar") => TypeKind::Scalar,
            Tok::Name("type") => TypeKind::Object,
            Tok::Name("interface") => TypeKind::Interface,
            Tok::Name("union") => TypeKind::Union,
            Tok::Name("enum") => TypeKind::Enum,
            Tok::Name("input") => TypeKind::Input,
            Tok::Name("extend" | "directive") => {
                return Err(error(
                    format!(
                        "{} definitions are not supported in a schema document",
                        self.tok.describe()
                    ),
                    pos,
                ))
            }
            _ => {
                return self.unexpected(
                    "a type-system definition (schema, scalar, type, interface, union, enum \
                     or input)",
                )
            }
        };
        self.bump()?;
        let name = match kind {
            TypeKind::Schema => String::new(),
            _ => self.name("the name of the type")?,
        };
        let mut interfaces = Vec::new();
        if matches!(kind, TypeKind::Object | TypeKind::Interface)
            && self.eat(Tok::Name("implements"))?
        {
            self.eat(Tok::Amp)?;
            loop {
                interfaces.push(self.name("the name of an interface")?);
                if !self.eat(Tok::Amp)? {
                    break;
                }
            }
        }
        let directives = self.directives(true)?;
        let mut fields = Vec::new();
        let mut members = Vec::new();
        match kind {
            TypeKind::Scalar => (),
            TypeKind::Union => {
                if self.eat(Tok::Eq)? {
                    self.eat(Tok::Pipe)?;
                    loop {
                        members.push(self.name("the name of a member type")?);
                        if !self.eat(Tok::Pipe)? {
                            break;
                        }
                    }
                }
            }
            // A `schema` block must have its operations; the fields of any
            // other definition may be left out with their braces.
            _ if kind == TypeKind::Schema || self.tok == Tok::LBrace => {
                self.expect(Tok::LBrace, "'{'")?;
                loop {
                    fields.push(self.field_definition(kind)?);
                    if self.eat(Tok::RBrace)? {
                        break;
                    }
                }
            }
            _ => (),
        }
        Ok(TypeDefinition {
            kind,
            description,
            name,
            interfaces,
            directives,
            fields,
            members,
            pos,
        })
    }

    /// One entry between the braces of a definition of kind `kind`.
    fn field_definition(&mut self, kind: TypeKind) -> Result<FieldDefinition, ParseError> {
        let description = self.description()?;
        let pos = self.pos;
        let name = self.name(match kind {
            TypeKind::Enum => "the name of an enum value",
            TypeKind::Schema => "an operation (query, mutation or subscription)",
            _ => "the name of a field",
        })?;
        let mut arguments = Vec::new();
        if matches!(kind, TypeKind::Object | TypeKind::Interface) && self.eat(Tok::LParen)? {
            loop {
                arguments.push(self.input_value_definition()?);
                if self.eat(Tok::RParen)? {
                    break;
                }
            }
        }
        let ty = if kind == TypeKind::Enum {
            None
        } else {
            self.expect(Tok::Colon, "':' and a type")?;
            Some(self.type_expr()?)
        };
        let default = if kind == TypeKind::Input && self.eat(Tok::Eq)? {
            Some(self.value(true, 1)?)
        } else {
            None
        };
        let directives = self.directives(true)?;
        Ok(FieldDefinition {
            description,
            name,
            arguments,
            ty,
            default,
            directives,
            pos,
        })
    }

    fn input_value_definition(&mut self) -> Result<InputValueDefinition, ParseError> {
        let description = self.description()?;
        let pos = self.pos;
        let name = self.name("the name of an argument")?;
        self.expect(Tok::Colon, "':' and the argument's type")?;
        let ty = self.type_expr()?;
        let default = if self.eat(Tok::Eq)? {
            Some(self.value(true, 1)?)
        } else {
            None
        };
        let directives = self.directives(true)?;
        Ok(InputValueDefinition {
            description,
            name,
            ty,
            default,
            directives,
            pos,
        })
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn p(line: u32, column: u32) -> Pos {
        Pos { line, column }
    }

    fn ok(text: &str) -> Document {
        match parse(text) {
            Ok(doc) => doc,
            Err(e) => panic!("{:?} did not parse: {:?}", text, e),
        }
    }

    fn err(text: &str) -> ParseError {
        match parse(text) {
            Ok(doc) => panic!("{:?} parsed: {:?}", text, doc),
            Err(e) => e,
        }
    }

    /// Asserts that `text` fails at `pos` with a message holding every `part`.
    fn err_at(text: &str, pos: Pos, parts: &[&str]) {
        let e = err(text);
        assert_eq!(e.pos, pos, "{:?}: {}", text, e.message);
        for part in parts {
            assert!(
                e.message.contains(part),
                "{:?}: message {:?} lacks {:?}",
                text,
                e.message,
                part
            );
        }
    }

    fn field(sel: &Selection) -> &Field {
        match sel {
            Selection::Field(f) => f,
            other => panic!("not a field: {:?}", other),
        }
    }

    /// The value of the argument in `{f(a: <text>)}`.
    fn val(text: &str) -> Value {
        let doc = ok(&format!("{{f(a: {})}}", text));
        field(&doc.operations[0].selection[0]).arguments[0].1.clone()
    }

    fn val_err(text: &str) -> ParseError {
        err(&format!("{{f(a: {})}}", text))
    }

    fn s(text: &str) -> Value {
        Value::String(text.to_string())
    }

    fn named(name: &str) -> TypeExpr {
        TypeExpr::Named(name.to_string())
    }

    fn list(ty: TypeExpr) -> TypeExpr {
        TypeExpr::List(Box::new(ty))
    }

    fn non_null(ty: TypeExpr) -> TypeExpr {
        TypeExpr::NonNull(Box::new(ty))
    }

    // ----- operations -----

    #[test]
    fn anonymous_shorthand() {
        let doc = ok("{ a }");
        assert!(doc.fragments.is_empty());
        assert_eq!(
            doc.operations,
            vec![Operation {
                kind: OperationKind::Query,
                name: None,
                variables: vec![],
                directives: vec![],
                selection: vec![Selection::Field(Field {
                    alias: None,
                    name: "a".into(),
                    arguments: vec![],
                    directives: vec![],
                    selection: vec![],
                    pos: p(1, 3),
                })],
                pos: p(1, 1),
            }]
        );
    }

    #[test]
    fn operation_kinds_and_names() {
        let doc = ok("query A { a }\nmutation B { b }\nsubscription C { c }\nquery { d }\nmutation { e }");
        let kinds: Vec<_> = doc.operations.iter().map(|o| (o.kind, o.name.as_deref(), o.pos)).collect();
        assert_eq!(
            kinds,
            vec![
                (OperationKind::Query, Some("A"), p(1, 1)),
                (OperationKind::Mutation, Some("B"), p(2, 1)),
                (OperationKind::Subscription, Some("C"), p(3, 1)),
                (OperationKind::Query, None, p(4, 1)),
                (OperationKind::Mutation, None, p(5, 1)),
            ]
        );
    }

    #[test]
    fn keywords_are_ordinary_names_elsewhere() {
        // An operation may be named after a keyword, and so may fields.
        let doc = ok("query query { query mutation fragment on true null type }");
        assert_eq!(doc.operations[0].name.as_deref(), Some("query"));
        let names: Vec<_> = doc.operations[0].selection.iter().map(|s| field(s).name.clone()).collect();
        assert_eq!(names, ["query", "mutation", "fragment", "on", "true", "null", "type"]);
        let doc = ok("fragment query on on { a }");
        assert_eq!(doc.fragments[0].name, "query");
        assert_eq!(doc.fragments[0].type_condition, "on");
    }

    #[test]
    fn operation_directives() {
        let doc = ok("query Q @a @b(x: 1) { f }");
        assert_eq!(
            doc.operations[0].directives,
            vec![
                Directive { name: "a".into(), arguments: vec![], pos: p(1, 9) },
                Directive {
                    name: "b".into(),
                    arguments: vec![("x".into(), Value::Int("1".into()))],
                    pos: p(1, 12),
                },
            ]
        );
        let doc = ok("subscription @live { f }");
        assert_eq!(doc.operations[0].name, None);
        assert_eq!(doc.operations[0].directives[0].name, "live");
    }

    #[test]
    fn variable_definitions() {
        let doc = ok(
            "query Q($a: Int, $b: [String!]! = [\"x\"] $c: Pos = {x: 1, y: 2.5} @deprecated(reason: \"no\") @x, $d: [[Int]!]) { f }",
        );
        let vars = &doc.operations[0].variables;
        assert_eq!(vars.len(), 4);
        assert_eq!(
            vars[0],
            VariableDef { name: "a".into(), ty: named("Int"), default: None, pos: p(1, 9) }
        );
        assert_eq!(vars[1].name, "b");
        assert_eq!(vars[1].ty, non_null(list(non_null(named("String")))));
        assert_eq!(vars[1].default, Some(Value::List(vec![s("x")])));
        assert_eq!(vars[1].pos, p(1, 18));
        assert_eq!(
            vars[2].default,
            Some(Value::Object(vec![
                ("x".into(), Value::Int("1".into())),
                ("y".into(), Value::Float("2.5".into())),
            ]))
        );
        assert_eq!(vars[3].ty, list(non_null(list(named("Int")))));
        // An anonymous operation may declare variables too.
        let doc = ok("query ($a: Int = 3) { f(x: $a) }");
        assert_eq!(doc.operations[0].variables[0].default, Some(Value::Int("3".into())));
    }

    #[test]
    fn variable_definition_errors() {
        err_at("query () { a }", p(1, 8), &["variable definition", "found ')'"]);
        err_at("query Q($a) { a }", p(1, 11), &["expected ':'", "found ')'"]);
        err_at("query Q(a: Int) { a }", p(1, 9), &["found name \"a\""]);
        err_at("query Q($a: ) { a }", p(1, 13), &["expected a type name", "found ')'"]);
        err_at("query Q($a: [Int) { a }", p(1, 17), &["expected ']'", "found ')'"]);
        err_at("query Q($a: Int!!) { a }", p(1, 17), &["found '!'"]);
        err_at("query Q($a: Int = ) { a }", p(1, 19), &["expected a value", "found ')'"]);
        // Defaults and the directives of a variable definition are constant.
        err_at("query Q($a: Int = $b) { a }", p(1, 19), &["constant", "'$'"]);
        err_at("query Q($a: [Int] = [1, $b]) { a }", p(1, 25), &["constant"]);
        err_at("query Q($a: Int @d(x: $b)) { a }", p(1, 23), &["constant"]);
        err_at("query Q($a: Int { a }", p(1, 17), &["found '{'"]);
        err_at("query Q($: Int) { a }", p(1, 10), &["variable name", "found ':'"]);
    }

    // ----- selections -----

    #[test]
    fn fields() {
        let doc = ok("{\n  x: y(a: 1, b: $v) @skip(if: true) @z {\n    leaf\n  }\n  other\n}");
        let sel = &doc.operations[0].selection;
        assert_eq!(sel.len(), 2);
        let f = field(&sel[0]);
        assert_eq!(f.alias.as_deref(), Some("x"));
        assert_eq!(f.name, "y");
        assert_eq!(f.pos, p(2, 3));
        assert_eq!(
            f.arguments,
            vec![
                ("a".to_string(), Value::Int("1".into())),
                ("b".to_string(), Value::Variable("v".into())),
            ]
        );
        assert_eq!(
            f.directives,
            vec![
                Directive {
                    name: "skip".into(),
                    arguments: vec![("if".into(), Value::Boolean(true))],
                    pos: p(2, 21),
                },
                Directive { name: "z".into(), arguments: vec![], pos: p(2, 37) },
            ]
        );
        let leaf = field(&f.selection[0]);
        assert_eq!((leaf.name.as_str(), leaf.pos), ("leaf", p(3, 5)));
        assert!(leaf.selection.is_empty() && leaf.alias.is_none());
        assert_eq!(field(&sel[1]).name, "other");
        assert_eq!(field(&sel[1]).pos, p(5, 3));
    }

    #[test]
    fn field_errors() {
        err_at("{}", p(1, 2), &["expected a selection", "found '}'"]);
        err_at("{ a {} }", p(1, 6), &["expected a selection", "found '}'"]);
        err_at("{ a() }", p(1, 5), &["expected an argument name", "found ')'"]);
        err_at("{ a @d() }", p(1, 8), &["expected an argument name", "found ')'"]);
        err_at("{ a: }", p(1, 6), &["field name", "found '}'"]);
        err_at("{ a(b: ) }", p(1, 8), &["expected a value", "found ')'"]);
        err_at("{ a(b) }", p(1, 6), &["expected ':'", "found ')'"]);
        err_at("{ a(1: 2) }", p(1, 5), &["argument name", "found number 1"]);
        err_at("{ a @ }", p(1, 7), &["directive name", "found '}'"]);
        err_at("{ a", p(1, 4), &["found end of document"]);
        err_at("{ a(b: 1", p(1, 9), &["found end of document"]);
        err_at("{ a } }", p(1, 7), &["operation or fragment definition", "found '}'"]);
        err_at("{ 1 }", p(1, 3), &["expected a selection", "found number 1"]);
        err_at("{ \"a\" }", p(1, 3), &["found a string"]);
        err_at("query Q", p(1, 8), &["expected '{'", "found end of document"]);
        err_at("query Q a", p(1, 9), &["expected '{'", "found name \"a\""]);
        err_at("{\n  a: b\n  ?\n}", p(3, 3), &["unexpected character '?'"]);
        err_at("{ a | b }", p(1, 5), &["found '|'"]);
        err_at("{ a & b }", p(1, 5), &["found '&'"]);
        err_at("{ a = b }", p(1, 5), &["found '='"]);
    }

    #[test]
    fn fragment_spreads_and_inline_fragments() {
        let doc = ok("{ ...F ...G @a ... on T { a } ... on U @b { b } ... { c } ... @d { d } }");
        let sel = &doc.operations[0].selection;
        assert_eq!(
            sel[0],
            Selection::FragmentSpread { name: "F".into(), directives: vec![], pos: p(1, 3) }
        );
        match &sel[1] {
            Selection::FragmentSpread { name, directives, pos } => {
                assert_eq!((name.as_str(), *pos), ("G", p(1, 8)));
                assert_eq!(directives[0].name, "a");
            }
            other => panic!("{:?}", other),
        }
        match &sel[2] {
            Selection::InlineFragment { type_condition, directives, selection, pos } => {
                assert_eq!(type_condition.as_deref(), Some("T"));
                assert!(directives.is_empty());
                assert_eq!(field(&selection[0]).name, "a");
                assert_eq!(*pos, p(1, 16));
            }
            other => panic!("{:?}", other),
        }
        match &sel[3] {
            Selection::InlineFragment { type_condition, directives, selection, .. } => {
                assert_eq!(type_condition.as_deref(), Some("U"));
                assert_eq!(directives[0].name, "b");
                assert_eq!(field(&selection[0]).name, "b");
            }
            other => panic!("{:?}", other),
        }
        match &sel[4] {
            Selection::InlineFragment { type_condition, directives, selection, .. } => {
                assert_eq!(*type_condition, None);
                assert!(directives.is_empty());
                assert_eq!(field(&selection[0]).name, "c");
            }
            other => panic!("{:?}", other),
        }
        match &sel[5] {
            Selection::InlineFragment { type_condition, directives, selection, .. } => {
                assert_eq!(*type_condition, None);
                assert_eq!(directives[0].name, "d");
                assert_eq!(field(&selection[0]).name, "d");
            }
            other => panic!("{:?}", other),
        }
        assert_eq!(sel.len(), 6);
    }

    #[test]
    fn fragment_spread_errors() {
        // 'on' after '...' always opens a type condition.
        err_at("{ ...on }", p(1, 9), &["type name after 'on'", "found '}'"]);
        err_at("{ ... on T }", p(1, 12), &["expected '{'", "found '}'"]);
        err_at("{ a ... }", p(1, 9), &["after '...'", "found '}'"]);
        err_at("{ ... 1 }", p(1, 7), &["after '...'", "found number 1"]);
        err_at("{ ... @d }", p(1, 10), &["expected '{'"]);
        err_at("{ a .. }", p(1, 5), &["expected '...'"]);
        err_at("{ a . }", p(1, 5), &["expected '...'"]);
        err_at("{ ... {} }", p(1, 8), &["expected a selection"]);
    }

    #[test]
    fn fragment_definitions() {
        let doc = ok("fragment F on T @d(a: $v) { a ...G }\n\nfragment G on U { b }\nquery { ...F }");
        assert_eq!(doc.operations.len(), 1);
        assert_eq!(doc.fragments.len(), 2);
        let f = &doc.fragments[0];
        assert_eq!((f.name.as_str(), f.type_condition.as_str(), f.pos), ("F", "T", p(1, 1)));
        assert_eq!(
            f.directives,
            vec![Directive {
                name: "d".into(),
                arguments: vec![("a".into(), Value::Variable("v".into()))],
                pos: p(1, 17),
            }]
        );
        assert_eq!(f.selection.len(), 2);
        assert_eq!(doc.fragments[1].pos, p(3, 1));
        assert_eq!(doc.fragments[1].name, "G");
    }

    #[test]
    fn fragment_definition_errors() {
        err_at("fragment on on T { a }", p(1, 10), &["fragment name", "found name \"on\""]);
        err_at("fragment on T { a }", p(1, 10), &["not a valid fragment name"]);
        err_at("fragment F { a }", p(1, 12), &["expected 'on'", "found '{'"]);
        err_at("fragment F on { a }", p(1, 15), &["type name", "found '{'"]);
        err_at("fragment F on T", p(1, 16), &["expected '{'", "found end of document"]);
        err_at("fragment { a }", p(1, 10), &["fragment name", "found '{'"]);
        err_at("fragment F on T {}", p(1, 18), &["expected a selection"]);
    }

    // ----- documents -----

    #[test]
    fn empty_documents() {
        err_at("", p(1, 1), &["operation or fragment definition", "found end of document"]);
        err_at("  \n ", p(2, 2), &["found end of document"]);
        err_at("# only a comment\n,,,", p(2, 4), &["found end of document"]);
        err_at("\u{FEFF}", p(1, 2), &["found end of document"]);
    }

    #[test]
    fn type_system_definitions_are_refused() {
        for text in [
            "type Foo { a: Int }",
            "schema { query: Q }",
            "extend type Foo { b: Int }",
            "scalar Date",
            "interface I { a: Int }",
            "union U = A | B",
            "enum E { A B }",
            "input In { a: Int }",
            "directive @d on FIELD",
            "\"described\" type Foo { a: Int }",
            "\"\"\"described\"\"\" type Foo { a: Int }",
        ] {
            err_at(text, p(1, 1), &["type-system definitions are not supported"]);
        }
        err_at("{ a }\ntype Foo { a: Int }", p(2, 1), &["not supported", "found name \"type\""]);
        // Any other name is just not a definition.
        err_at("foo { a }", p(1, 1), &["operation or fragment definition", "found name \"foo\""]);
        err_at("Query { a }", p(1, 1), &["found name \"Query\""]);
    }

    #[test]
    fn kitchen_sink() {
        let text = r##"
# Copyright-style comment, with "quotes" and { braces }
query queryName($foo: ComplexType, $site: Site = MOBILE) @onQuery {
  whoever123is: node(id: [123, 456]) {
    id ,
    ... on User @onInlineFragment {
      field2 {
        id ,
        alias: field1(first:10, after:$foo,) @include(if: $foo) {
          id,
          ...frag @onFragmentSpread
        }
      }
    }
    ... @skip(unless: $foo) {
      id
    }
    ... {
      id
    }
  }
}

mutation likeStory @onMutation {
  like(story: 123) @onField {
    story {
      id @onField
    }
  }
}

subscription StoryLikeSubscription(
  $input: StoryLikeSubscribeInput @onVariableDefinition
) @onSubscription {
  storyLikeSubscribe(input: $input) {
    story {
      likers {
        count
      }
      likeSentence {
        text
      }
    }
  }
}

fragment frag on Friend @onFragmentDefinition {
  foo(
    size: $size
    bar: $b
    obj: {key: "value", block: """

      block string uses \"""

    """}
  )
}

{
  unnamed(truthy: true, falsy: false, nullish: null),
  query
}

{ __typename }
"##;
        let doc = ok(text);
        assert_eq!(doc.operations.len(), 5);
        assert_eq!(doc.fragments.len(), 1);
        assert_eq!(doc.operations[0].pos, p(3, 1));
        assert_eq!(doc.operations[0].variables[1].default, Some(Value::Enum("MOBILE".into())));
        assert_eq!(doc.operations[2].variables.len(), 1);
        let foo = field(&doc.fragments[0].selection[0]);
        assert_eq!(
            foo.arguments[2].1,
            Value::Object(vec![
                ("key".into(), s("value")),
                ("block".into(), s("block string uses \"\"\"")),
            ])
        );
        assert_eq!(field(&doc.operations[4].selection[0]).name, "__typename");
    }

    // ----- lexing -----

    #[test]
    fn ignored_tokens() {
        let a = ok("{a b c}");
        // Commas, comments, a BOM and any whitespace change nothing but positions.
        let b = ok("\u{FEFF}{,,a,# comment } \" \\ é\n\tb\r\n,c # trailing comment without newline\r}#");
        let names = |d: &Document| -> Vec<String> {
            d.operations[0].selection.iter().map(|s| field(s).name.clone()).collect()
        };
        assert_eq!(names(&a), names(&b));
        assert_eq!(names(&a), ["a", "b", "c"]);
        // Commas are insignificant even in odd places.
        assert_eq!(ok("{ a(,x: 1,,y: 2,) }"), ok("{ a( x: 1  y: 2 ) }"));
        assert_eq!(val("[,1,,2,]"), val("[1 2]"));
        // A BOM is ignored anywhere between tokens.
        assert_eq!(names(&ok("{a\u{FEFF}b\u{FEFF} c}")), ["a", "b", "c"]);
    }

    #[test]
    fn positions() {
        // \n, \r\n and a bare \r each end a line.
        let doc = ok("{\n  a\r\n   b\r    c\n}");
        let pos: Vec<_> = doc.operations[0].selection.iter().map(|s| field(s).pos).collect();
        assert_eq!(pos, [p(2, 3), p(3, 4), p(4, 5)]);
        // Columns count scalar values, not bytes or UTF-16 units.
        err_at("{ a(s: \"h\u{e9}\u{e9}\") ? }", p(1, 15), &["'?'"]);
        err_at("{ a(s: \"\u{1F600}\") ? }", p(1, 13), &["'?'"]);
        err_at("{ a # \u{1F600}\u{e9}\n ? }", p(2, 2), &["'?'"]);
        err_at("# \u{1F600}\u{e9}", p(1, 5), &["end of document"]);
        // A BOM is one column.
        assert_eq!(ok("\u{FEFF}{ a }").operations[0].pos, p(1, 2));
        // Lines inside a block string count.
        err_at("{ a(s: \"\"\"\n\r\n\r\"\"\") ? }", p(4, 6), &["'?'"]);
        // Escapes are counted as written.
        err_at("{ a(s: \"\\u0041\\n\") ? }", p(1, 20), &["'?'"]);
        // A non-ASCII character outside a string or comment is not a token.
        err_at("{ \u{e9} }", p(1, 3), &["unexpected character '\u{e9}'"]);
        err_at("{ a\u{a0}b }", p(1, 4), &["unexpected character"]);
        err_at("{ a \u{0} }", p(1, 5), &["unexpected character"]);
    }

    #[test]
    fn names() {
        let doc = ok("{ _ __a _1 aZ09_ }");
        let names: Vec<_> = doc.operations[0].selection.iter().map(|s| field(s).name.clone()).collect();
        assert_eq!(names, ["_", "__a", "_1", "aZ09_"]);
        err_at("{ a-b }", p(1, 5), &["expected a digit", "'b'"]);
        err_at("{ a%b }", p(1, 4), &["unexpected character '%'"]);
    }

    #[test]
    fn integers() {
        for text in ["0", "-0", "7", "123", "-12", "9223372036854775808123456789"] {
            assert_eq!(val(text), Value::Int(text.to_string()), "{}", text);
        }
        // A number ends at punctuation or ignored characters.
        assert_eq!(val("[1,2]"), Value::List(vec![Value::Int("1".into()), Value::Int("2".into())]));
        assert_eq!(val("[0]"), Value::List(vec![Value::Int("0".into())]));
        assert_eq!(val("[1-2]"), Value::List(vec![Value::Int("1".into()), Value::Int("-2".into())]));
    }

    #[test]
    fn floats() {
        for text in [
            "1.5", "-1.5e3", "1e10", "1E-2", "0.0", "-0.0", "1.5e+3", "0e0", "123.456E789",
            "0.000001", "6.0221413e23",
        ] {
            assert_eq!(val(text), Value::Float(text.to_string()), "{}", text);
        }
    }

    #[test]
    fn number_errors() {
        // {f(a: X)} puts X at column 7.
        let at = |text: &str, column: u32, part: &str| {
            let e = val_err(text);
            assert_eq!(e.pos, p(1, column), "{}: {}", text, e.message);
            assert!(e.message.contains(part), "{}: {}", text, e.message);
        };
        at("01", 8, "leading zero");
        at("-01", 9, "leading zero");
        at("00", 8, "leading zero");
        at("1.", 9, "expected a digit");
        at(".5", 7, "expected '...'");
        at("1e", 9, "expected a digit");
        at("1e+", 10, "expected a digit");
        at("1.e3", 9, "expected a digit");
        at("1.0e", 11, "expected a digit");
        at("-", 8, "expected a digit");
        at("- 1", 8, "expected a digit");
        at("+1", 7, "unexpected character '+'");
        at("--1", 8, "expected a digit");
        // The lookahead restrictions: no name start and no '.' after a number.
        at("0x1F", 8, "end of the number");
        at("1a", 8, "end of the number");
        at("1_0", 8, "end of the number");
        at("1.5x", 10, "end of the number");
        at("1.2.3", 10, "end of the number");
        at("1e3.4", 10, "end of the number");
        at("1e3e4", 10, "end of the number");
        at("1.0E", 11, "expected a digit");
        at("0.", 9, "expected a digit");
        at("1...", 9, "expected a digit");
        at("123abc", 10, "found 'a'");
    }

    #[test]
    fn strings() {
        assert_eq!(val(r#""""#), s(""));
        assert_eq!(val(r#""simple""#), s("simple"));
        assert_eq!(val(r#"" white space ""#), s(" white space "));
        assert_eq!(val(r#""a\"b\\c\/d\b\f\n\r\te""#), s("a\"b\\c/d\u{8}\u{c}\n\r\te"));
        assert_eq!(val(r#""\u0041\u00e9\u00E9\uFFFF\u0000""#), s("A\u{e9}\u{e9}\u{ffff}\u{0}"));
        assert_eq!(val("\"unescaped \u{e9} \u{1F600} # , { }\""), s("unescaped \u{e9} \u{1F600} # , { }"));
        // A tab is allowed raw; so is DEL.
        assert_eq!(val("\"a\tb\u{7f}\""), s("a\tb\u{7f}"));
        // Surrogate pairs combine.
        assert_eq!(val(r#""\uD83D\uDE00""#), s("\u{1F600}"));
        assert_eq!(val(r#""\ud83d\ude00!""#), s("\u{1F600}!"));
        assert_eq!(val(r#""\uD800\uDC00\uDBFF\uDFFF""#), s("\u{10000}\u{10FFFF}"));
        // The variable-width form.
        assert_eq!(val(r#""\u{41}\u{1F600}\u{0}\u{10FFFF}\u{00000041}\u{e9}""#), s("A\u{1F600}\u{0}\u{10FFFF}A\u{e9}"));
        // An empty string followed by another token.
        assert_eq!(val(r#"["" "a"]"#), Value::List(vec![s(""), s("a")]));
        // "\u" forms right before the closing quote.
        assert_eq!(val(r#""\u0041""#), s("A"));
    }

    #[test]
    fn string_errors() {
        // {f(a: X)} puts X at column 7.
        let at = |text: &str, column: u32, part: &str| {
            let e = val_err(text);
            assert_eq!(e.pos, p(1, column), "{}: {}", text, e.message);
            assert!(e.message.contains(part), "{}: {}", text, e.message);
        };
        at(r#""abc"#, 7, "unterminated string");
        at("\"abc\ndef\"", 7, "unterminated string");
        at("\"abc\rdef\"", 7, "unterminated string");
        at(r#""abc\""#, 7, "unterminated string");
        at(r#""\"#, 8, "invalid escape sequence");
        at(r#""a\x""#, 9, "invalid escape sequence");
        at(r#""\a""#, 8, "found 'a'");
        at("\"\\\u{e9}\"", 8, "invalid escape sequence");
        at(r#""\U0041""#, 8, "invalid escape sequence");
        at(r#""\u12G4""#, 8, "four hex digits");
        at(r#""\u123""#, 8, "four hex digits");
        at(r#""\u""#, 8, "four hex digits");
        at(r#""\u"#, 8, "four hex digits");
        // Lone surrogates.
        at(r#""\uD83D""#, 8, "lone surrogate");
        at(r#""\uDE00""#, 8, "lone surrogate");
        at(r#""\uD83Dx""#, 8, "lone surrogate");
        at(r#""\uD83D\n""#, 8, "lone surrogate");
        at(r#""\uD83D\u0041""#, 8, "lone surrogate");
        at(r#""\uD83D\uD83D""#, 8, "lone surrogate");
        at(r#""\uDE00\uD83D""#, 8, "lone surrogate");
        at(r#""\uD83D\u{DE00}""#, 8, "lone surrogate");
        at(r#""ab\uD83D\uDE0""#, 10, "four hex digits");
        // The variable-width form takes scalar values only.
        at(r#""\u{D800}""#, 8, "surrogate");
        at(r#""\u{DFFF}""#, 8, "surrogate");
        at(r#""\u{110000}""#, 8, "beyond U+10FFFF");
        at(r#""\u{FFFFFFFFFFFFFFFFFFFF}""#, 8, "beyond U+10FFFF");
        at(r#""\u{}""#, 8, "expected a hex digit");
        at(r#""\u{41""#, 8, "expected a hex digit or '}'");
        at(r#""\u{4 1}""#, 8, "expected a hex digit or '}'");
        at(r#""\u{g}""#, 8, "expected a hex digit");
        at(r#""\u{"#, 8, "expected a hex digit in");
        // Control characters must be escaped.
        at("\"a\u{1}\"", 9, "control character");
        at("\"\u{0}\"", 8, "control character");
        at("\"a\u{1f}\"", 9, "control character");
        at("\"\u{8}\"", 8, "control character");
        at("\"\u{c}\"", 8, "control character");
    }

    #[test]
    fn block_strings() {
        let b = |body: &str| val(&format!("\"\"\"{}\"\"\"", body));
        assert_eq!(b(""), s(""));
        assert_eq!(b("simple"), s("simple"));
        assert_eq!(b(" white space "), s(" white space "));
        assert_eq!(b("contains \" quote"), s("contains \" quote"));
        assert_eq!(b("two \"\" quotes"), s("two \"\" quotes"));
        assert_eq!(b("contains \\\"\"\" triple quote"), s("contains \"\"\" triple quote"));
        assert_eq!(b("\\\"\"\""), s("\"\"\""));
        // No other escape is interpreted.
        assert_eq!(b("unescaped \\n\\r\\b\\t\\f\\u1234 \\\\ \\\" x"), s("unescaped \\n\\r\\b\\t\\f\\u1234 \\\\ \\\" x"));
        assert_eq!(b("multi\nline"), s("multi\nline"));
        assert_eq!(b("multi\rline\r\nnormalized"), s("multi\nline\nnormalized"));
        assert_eq!(b("slashes \\\\ \\/"), s("slashes \\\\ \\/"));
        assert_eq!(b("unicode \u{e9} \u{1F600}"), s("unicode \u{e9} \u{1F600}"));
        // Common indentation is removed, and leading and trailing blank lines.
        assert_eq!(
            b("\n    Hello,\n      World!\n\n    Yours,\n      GraphQL.\n  "),
            s("Hello,\n  World!\n\nYours,\n  GraphQL.")
        );
        assert_eq!(
            b("\n\n    spans\n      multiple\n        lines\n\n    "),
            s("spans\n  multiple\n    lines")
        );
        // The first line does not count toward the indent, and keeps its own.
        assert_eq!(b("  first\n    second\n   third"), s("  first\n second\nthird"));
        assert_eq!(b("  x"), s("  x"));
        // Tabs are indentation too.
        assert_eq!(b("\n\t\ta\n\t\t\tb\n"), s("a\n\tb"));
        // Blank lines inside are kept; whitespace-only lines lose the indent.
        assert_eq!(b("\n  a\n \n      \n  b\n"), s("a\n\n    \nb"));
        // Only blank lines.
        assert_eq!(b("\n   \n\t\n"), s(""));
        assert_eq!(b("   "), s(""));
        // Trailing whitespace on a line is kept.
        assert_eq!(b("\n  a  \n  b\t\n"), s("a  \nb\t"));
        // A lone unindented line sets the common indent to zero.
        assert_eq!(b("\n    a\nb\n"), s("    a\nb"));
        // Six quotes are an empty block string.
        assert_eq!(val("[\"\"\"\"\"\" 1]"), Value::List(vec![s(""), Value::Int("1".into())]));
        // A block string works wherever a string does.
        let doc = ok("{ f(a: \"\"\"x\"\"\", b: \"\"\"y\"\"\") @d(c: \"\"\"z\"\"\") }");
        assert_eq!(field(&doc.operations[0].selection[0]).arguments[1].1, s("y"));
    }

    #[test]
    fn block_string_errors() {
        err_at("{f(a: \"\"\"abc)}", p(1, 7), &["unterminated block string"]);
        err_at("{f(a: \"\"\"abc\"\")}", p(1, 7), &["unterminated block string"]);
        err_at("{f(a: \"\"\"abc\\\"\"\")}", p(1, 7), &["unterminated block string"]);
        err_at("{f(a: \"\"\"\n\n", p(1, 7), &["unterminated block string"]);
        err_at("{f(a: \"\"\"a\u{1}\"\"\")}", p(1, 11), &["control character"]);
        err_at("{f(a: \"\"\"\n\u{0}\"\"\")}", p(2, 1), &["control character"]);
        // Four closing quotes: the block ends at the first three.
        err_at("{f(a: \"\"\"a\"\"\"\")}", p(1, 14), &["unterminated string"]);
    }

    #[test]
    fn values() {
        assert_eq!(val("$v"), Value::Variable("v".into()));
        assert_eq!(val("$ v"), Value::Variable("v".into()));
        assert_eq!(val("true"), Value::Boolean(true));
        assert_eq!(val("false"), Value::Boolean(false));
        assert_eq!(val("null"), Value::Null);
        assert_eq!(val("RED"), Value::Enum("RED".into()));
        assert_eq!(val("True"), Value::Enum("True".into()));
        assert_eq!(val("nulls"), Value::Enum("nulls".into()));
        assert_eq!(val("on"), Value::Enum("on".into()));
        assert_eq!(val("[]"), Value::List(vec![]));
        assert_eq!(val("{}"), Value::Object(vec![]));
        assert_eq!(
            val("[1, 2.0, \"x\", true, null, E, $v, [], {}]"),
            Value::List(vec![
                Value::Int("1".into()),
                Value::Float("2.0".into()),
                s("x"),
                Value::Boolean(true),
                Value::Null,
                Value::Enum("E".into()),
                Value::Variable("v".into()),
                Value::List(vec![]),
                Value::Object(vec![]),
            ])
        );
        assert_eq!(
            val("{a: 1, b: {c: [$v]} true: false, a: 2}"),
            Value::Object(vec![
                ("a".into(), Value::Int("1".into())),
                (
                    "b".into(),
                    Value::Object(vec![("c".into(), Value::List(vec![Value::Variable("v".into())]))])
                ),
                ("true".into(), Value::Boolean(false)),
                ("a".into(), Value::Int("2".into())),
            ])
        );
    }

    #[test]
    fn value_errors() {
        // {f(a: X)} puts X at column 7.
        let at = |text: &str, column: u32, part: &str| {
            let e = val_err(text);
            assert_eq!(e.pos, p(1, column), "{}: {}", text, e.message);
            assert!(e.message.contains(part), "{}: {}", text, e.message);
        };
        at("$", 8, "variable name");
        at("$1", 8, "variable name");
        at("[1", 9, "expected a value, found ')'");
        at("[1}", 9, "expected a value, found '}'");
        at("{a}", 9, "expected ':'");
        at("{a: }", 11, "expected a value, found '}'");
        at("{a: 1", 12, "object field name or '}'");
        at("{1: 1}", 8, "object field name");
        at("{\"a\": 1}", 8, "found a string");
        at("{$a: 1}", 8, "found '$'");
        at("@d", 7, "expected a value, found '@'");
        at(":", 7, "expected a value, found ':'");
        at("!", 7, "expected a value, found '!'");
        at("...", 7, "expected a value, found '...'");
    }

    #[test]
    fn types() {
        let ty = |text: &str| ok(&format!("query($v: {}) {{ a }}", text)).operations[0].variables[0].ty.clone();
        assert_eq!(ty("Int"), named("Int"));
        assert_eq!(ty("Int!"), non_null(named("Int")));
        assert_eq!(ty("[Int]"), list(named("Int")));
        assert_eq!(ty("[Int!]"), list(non_null(named("Int"))));
        assert_eq!(ty("[Int]!"), non_null(list(named("Int"))));
        assert_eq!(ty("[ [ Int! ]! ]!"), non_null(list(non_null(list(non_null(named("Int")))))));
        assert_eq!(ty("[[[T]]]"), list(list(list(named("T")))));
    }

    // ----- limits and robustness -----

    fn nested_selection(depth: usize) -> String {
        format!("{}{}", "{a".repeat(depth), "}".repeat(depth))
    }

    fn nested_inline(depth: usize) -> String {
        format!("{{a{}{}}}", "...{a".repeat(depth - 1), "}".repeat(depth - 1))
    }

    fn nested_list(depth: usize) -> String {
        format!("{{f(a: {}{})}}", "[".repeat(depth), "]".repeat(depth))
    }

    fn nested_object(depth: usize) -> String {
        format!("{{f(a: {}1{})}}", "{k:".repeat(depth), "}".repeat(depth))
    }

    fn nested_type(depth: usize) -> String {
        format!("query($v: {}T{}){{a}}", "[".repeat(depth), "]!".repeat(depth))
    }

    #[test]
    fn nesting_limits() {
        ok(&nested_selection(MAX_DEPTH));
        ok(&nested_inline(MAX_DEPTH));
        ok(&nested_list(MAX_DEPTH));
        ok(&nested_object(MAX_DEPTH));
        ok(&nested_type(MAX_DEPTH));
        ok(&format!("fragment F on T {}", nested_selection(MAX_DEPTH)));

        // The error is at the opening token that goes one too deep.
        err_at(
            &nested_selection(MAX_DEPTH + 1),
            p(1, 2 * MAX_DEPTH as u32 + 1),
            &["selection sets are nested more than 64 deep"],
        );
        let e = err(&nested_inline(MAX_DEPTH + 1));
        assert!(e.message.contains("selection sets"), "{}", e.message);
        err_at(
            &nested_list(MAX_DEPTH + 1),
            p(1, 7 + MAX_DEPTH as u32),
            &["list and object values are nested more than 64 deep"],
        );
        let e = err(&nested_object(MAX_DEPTH + 1));
        assert!(e.message.contains("list and object values"), "{}", e.message);
        let e = err(&nested_type(MAX_DEPTH + 1));
        assert!(e.message.contains("list types"), "{}", e.message);
        let e = err(&format!("fragment F on T {}", nested_selection(MAX_DEPTH + 1)));
        assert!(e.message.contains("selection sets"), "{}", e.message);
        // Mixed lists and objects share the one limit.
        let mixed = format!("{{f(a: {}{})}}", "[{k:".repeat(33), "}]".repeat(33));
        assert!(err(&mixed).message.contains("list and object values"));
        let mixed = format!("{{f(a: {}1{})}}", "[{k:".repeat(32), "}]".repeat(32));
        ok(&mixed);
        // The limit is on depth, not on size.
        ok(&format!("{{{}}}", "a{b{c}} ".repeat(5000)));
        ok(&format!("{{f(a: [{}])}}", "[[1]] ".repeat(5000)));
    }

    #[test]
    fn deeply_nested_input_does_not_overflow() {
        let n = 200_000;
        let inputs = [
            "{".repeat(n),
            "{a".repeat(n),
            "{a{".repeat(n),
            "{...".repeat(n),
            "{...{".repeat(n),
            "{... on T".repeat(n),
            format!("{{f(a:{}", "[".repeat(n)),
            format!("{{f(a:{}", "{k:".repeat(n)),
            format!("{{f(a:{}", "[{k:".repeat(n)),
            format!("query($v:{}", "[".repeat(n)),
            format!("query($v:T={}", "[".repeat(n)),
            format!("query($v:T @d(a:{}", "[".repeat(n)),
            format!("{{a{}", "@d(a:[".repeat(n)),
            format!("fragment F on T{}", "{a".repeat(n)),
            "fragment ".repeat(n),
            "query ".repeat(n),
            "\"".repeat(n),
            "\"\"\"".repeat(n),
            "\\".repeat(n),
            format!("{{f(a:\"{}", "\\u{".repeat(n)),
            format!("{{f(a:\"\\u{{{}", "0".repeat(n)),
            format!("{{f(a:\"{}", "\\uD83D".repeat(n)),
            format!("{{f(a:{}", "-".repeat(n)),
            format!("{{f(a:{}", "1".repeat(n)),
            format!("{{f(a:1.{}e", "0".repeat(n)),
            "#".repeat(n),
            ",".repeat(n),
            "\r".repeat(n),
            "...".repeat(n),
            "$".repeat(n),
            "(".repeat(n),
            "[".repeat(n),
            "}".repeat(n),
            "\u{FEFF}".repeat(n),
        ];
        for input in &inputs {
            // Every one of these is malformed; what matters is that it returns.
            let e = parse(input).expect_err("malformed");
            assert!(e.pos.line >= 1 && e.pos.column >= 1);
            assert!(!e.message.is_empty());
        }
        // Long but well-formed and shallow input parses.
        let doc = ok(&format!("{{{}}}", "a ".repeat(n)));
        assert_eq!(doc.operations[0].selection.len(), n);
        ok(&format!("{{a{}}}", "@d".repeat(n)));
        ok(&format!("{{{}}}", "a:a(a:a)".repeat(n)));
        let doc = ok(&"{a}".repeat(n));
        assert_eq!(doc.operations.len(), n);
    }

    /// Parses `text`, checking only that it returns and that an error is sane.
    fn survives(text: &str) {
        if let Err(e) = parse(text) {
            assert!(e.pos.line >= 1 && e.pos.column >= 1, "{:?}: {:?}", text, e);
            assert!(!e.message.is_empty(), "{:?}", text);
            let lines = text.split(|c| c == '\n' || c == '\r').count() as u32;
            assert!(e.pos.line <= lines, "{:?}: {:?}", text, e);
        }
    }

    #[test]
    fn truncations_and_mutations_do_not_panic() {
        let docs: [&str; 6] = [
            r##"query Q($a: Int = 1, $b: [String!]! = ["x\n\u00e9\uD83D\uDE00\u{1F600}"] @d(x: {k: [1, 2.5e-3, null, true, E]})) @live {
  alias: field(arg: $a, obj: {a: -0, b: [[]], c: "é😀"}) @skip(if: false) {
    ... on Type @x { leaf }
    ...Spread @y(z: 1.0)
    ... { other(s: """
        block "string" \""" with
          indent é😀
        """) }
  }
}
# comment é
fragment Spread on Type @z { a b: c }
"##,
            "\u{FEFF}{ a, b ,c(x: \"\\\"\\\\\\/\\b\\f\\n\\r\\t\") }\r\nmutation M { m(v: 0.5E+10) }\rsubscription { s }",
            "{a{b{c{d{e{f(g:[[[{h:{i:[1,-2,3.0e1]}}]]]){j}}}}}}}",
            "query($v:[[T!]!]!=[[A]]@a@b(c:1)){...on T{...F@g}...@h{i}}fragment F on T{j:k}",
            "{ f(a: \"\"\"\n  \u{e9}\\\"\"\"\n\t\"\" \\u0041\n  \"\"\", b: \"\\u0041\\uD83D\\uDE00\\u{10FFFF}\") }",
            "type T { a: Int } extend schema @d \"desc\" scalar S",
        ];
        for doc in docs.iter().take(5) {
            ok(doc);
        }

        let replacements: &[u8] = &[
            0, 1, b'\t', b'\n', b'\r', b' ', b'!', b'"', b'#', b'$', b'&', b'(', b')', b'+', b',',
            b'-', b'.', b'0', b'1', b'9', b':', b'=', b'@', b'E', b'[', b'\\', b']', b'_', b'a',
            b'e', b'n', b'o', b'u', b'{', b'|', b'}', 0x7F, 0x80, 0xBB, 0xBF, 0xC3, 0xED, 0xEF,
            0xF0, 0xFF,
        ];
        let mut parsed = 0usize;
        for doc in &docs {
            let bytes = doc.as_bytes();
            // Every prefix and every suffix that is itself valid UTF-8.
            for i in 0..=doc.len() {
                if doc.is_char_boundary(i) {
                    survives(&doc[..i]);
                    survives(&doc[i..]);
                    parsed += 2;
                }
            }
            for i in 0..bytes.len() {
                // One byte replaced.
                for &r in replacements {
                    let mut m = bytes.to_vec();
                    m[i] = r;
                    survives(&String::from_utf8_lossy(&m));
                    parsed += 1;
                }
                // One byte removed.
                let mut m = bytes.to_vec();
                m.remove(i);
                survives(&String::from_utf8_lossy(&m));
                // One byte doubled.
                let mut m = bytes.to_vec();
                m.insert(i, bytes[i]);
                survives(&String::from_utf8_lossy(&m));
                // A token inserted.
                for ins in ["\"", "\"\"\"", "\\u", "...", "{", "[", "#", "$", "1e", "\\"] {
                    let mut m = bytes[..i].to_vec();
                    m.extend_from_slice(ins.as_bytes());
                    m.extend_from_slice(&bytes[i..]);
                    survives(&String::from_utf8_lossy(&m));
                }
                parsed += 12;
            }
        }

        // Several random mutations at once, from a fixed seed.
        let mut state: u64 = 0x9E37_79B9_7F4A_7C15;
        let mut rand = move || {
            state ^= state << 13;
            state ^= state >> 7;
            state ^= state << 17;
            state
        };
        for round in 0..20_000 {
            let mut m = docs[round % docs.len()].as_bytes().to_vec();
            for _ in 0..(1 + rand() % 6) {
                let i = (rand() % m.len() as u64) as usize;
                match rand() % 5 {
                    0 => m[i] = replacements[(rand() % replacements.len() as u64) as usize],
                    1 => m[i] = rand() as u8,
                    2 => {
                        m.remove(i);
                    }
                    3 => {
                        let j = (rand() % m.len() as u64) as usize;
                        m.swap(i, j);
                    }
                    _ => {
                        let j = (rand() % m.len() as u64) as usize;
                        let (lo, hi) = (i.min(j), i.max(j));
                        let chunk = m[lo..hi].to_vec();
                        m.splice(lo..lo, chunk);
                    }
                }
                if m.is_empty() {
                    m.push(b'{');
                }
            }
            survives(&String::from_utf8_lossy(&m));
            parsed += 1;
        }

        // Random token soup: grammatical pieces in no particular order.
        let pieces = [
            "{", "}", "(", ")", "[", "]", ":", "=", "!", "$", "@", "...", "|", "&", "query",
            "mutation", "subscription", "fragment", "on", "a", "b", "true", "null", "1", "-0",
            "2.5", "\"s\"", "\"\"\"b\"\"\"", " ", ",", "\n", "#c\n", "$v", "@d", "T",
        ];
        for _ in 0..20_000 {
            let mut text = String::new();
            for _ in 0..(1 + rand() % 40) {
                text.push_str(pieces[(rand() % pieces.len() as u64) as usize]);
                text.push(' ');
            }
            survives(&text);
            parsed += 1;
        }
        assert!(parsed > 50_000);
    }
}
