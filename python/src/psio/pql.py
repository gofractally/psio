"""A pql client: GraphQL text to pql, and the PSSZ answer to the GraphQL JSON response.

pql is the binary form of a GraphQL query.  A client compiles query text
against the schema a service publishes, sends the bytes, receives a PSSZ
answer and writes the standard GraphQL JSON response from it::

    schema = psio.pql.load_schema(schema_bytes)             # what the service publishes
    query = psio.pql.compile_query(schema, "{ item(id: 3) { id name } }")
    answer = send(query.request)                            # signature + pql; the answer is PSSZ
    text = psio.pql.read_answer(schema, query, answer)      # '{"data":{"item":{"id":3,"name":"item 3"}}}'

or, over a transport that carries bytes, :class:`PqlClient`.

A query that is asked many times is *prepared* once, from a text with
variables, and each request then carries only their values (docs/pql.md,
sections 3 and 4)::

    query = psio.pql.prepare(schema, "query($id: Int!) { item(id: $id) { id name } }")
    answer = send(psio.pql.prepared_request(schema, query, {"id": 3}))    # nothing is parsed or compiled
    text = psio.pql.read_answer(schema, query, answer)

This is a port of the client side of the Rust reference
(``rust/psio/src/graphql``: ``compile.rs``, ``service.rs``, ``schema.rs``; the
wire format is documented at the top of ``exec.rs``) and is replayed against
the same recorded corpus (``conformance/pql``).  Everything that needs names
happens here, once per query: fields are resolved to slots, aliases become
the response keys the client keeps, fragments are expanded, ``@skip`` /
``@include`` are decided, variables are substituted, and each argument value
becomes the PSSZ of its type.

Introspection (``__schema``, ``__type``) is answered by the client from the
schema it holds (:func:`is_introspection`, :func:`introspect`): a service
executes pql and knows no names.

Not here: interfaces, subscriptions, and the service side.

Custom scalars (a Schema IR ``Custom`` type with a text form) take the
``handlers`` every schema-driven entry point of this package takes: a mapping
of the custom id to a :class:`psio.Handler`.
"""

from __future__ import annotations

import json as _pyjson
from dataclasses import dataclass, field
from typing import Any, Callable, Dict, List, Mapping, NoReturn, Optional, Sequence, Tuple

from . import ir as _ir
from ._core import WIRE_CUSTOM_IDS, ReadLimits
from .errors import PsioError
from .graphql_parser import (
    Directive, Document, Field as AstField, FragmentSpread, GraphqlParseError, InlineFragment, Operation, Pos,
    Selection, TypeExpr, Value, parse_graphql,
)
from .schema import Schema, SchemaType
from .transcode import PsszJsonTranscoder
from .values import Variant

__all__ = [
    "PqlError", "PqlSchemaError", "PqlCompileError", "PqlRequestError", "PqlAnswerError", "GraphqlParseError",
    "PqlSchema", "ObjectType", "UnionType", "Field", "FieldType", "Arg", "PqlQuery", "Parameter", "PqlClient",
    "Outcome",
    "parse_graphql", "load_schema", "compile_query", "prepare", "prepared_values", "prepared_request",
    "derive_response", "read_answer", "request_error",
    "fold", "member_signature", "schema_hash", "variables_from_json", "is_introspection", "introspect", "to_sdl", "to_graphql",
    "SET", "ARGS", "ON", "TYPENAME", "INDEX", "MAX_DEPTH", "MAX_SELECTIONS", "NEEDS_VALUES", "SIGNATURE_START", "TYPENAME_SIGNATURE", "OTHER_SCHEMA",
    "PARAMETER", "PARAM_REQUIRED", "PARAM_DEFAULT", "MAX_PARAMETERS", "MAX_VALUE_BYTES",
]

# ── The wire constants (exec.rs) ─────────────────────────────────────────────

SET = 0x1000
ARGS = 0x2000
#: A type condition under a union: ``ON | member index``.
ON = 0x4000
#: The slot of ``__typename``.
TYPENAME = 0x0FFF
#: A list index in an error path (``INDEX | i``); otherwise the unit index of a field.
INDEX = 0x8000_0000
MAX_DEPTH = 32
#: The ``src`` of an argument whose value is a parameter's: the unit's low byte is the parameter's number.
PARAMETER = 3
#: A parameter table flag: the variable was declared non-null (``$id: Int!``).
PARAM_REQUIRED = 1
#: A parameter table flag: the parameter has a default, in the heap.
PARAM_DEFAULT = 2
#: The most parameters a query has (their count is the fourth byte of its header).
MAX_PARAMETERS = 255
#: The most bytes the parameter values of one request take (their offsets are 16 bits).
MAX_VALUE_BYTES = 0xFFFF

_U64 = (1 << 64) - 1
#: Where a query's signature starts.
SIGNATURE_START = 0xCBF2_9CE4_8422_2325
#: What ``__typename`` folds in.
TYPENAME_SIGNATURE = 0x5F5F_7479_7065_6E61
#: The answer byte for "compiled for other field definitions".
OTHER_SCHEMA = 2

_OTHER_DEFINITIONS = "the query was compiled for other definitions of the fields it uses"
_MALFORMED_ANSWER = "the answer is not a pql response"
_MALFORMED_PQL = "malformed pql"
_I_JSON_MAX = (1 << 53) - 1


def member_signature(index: int) -> int:
    """What a type condition on member ``index`` of a union folds in."""
    return (0x6F6E_0000_0000_0000 | index) & _U64


def fold(state: int, signature: int) -> int:
    """One step of a query's signature: xor, wrapping multiply, rotate left 23 (64 bits)."""
    x = ((state ^ signature) * 0x0000_0100_0000_01B3) & _U64
    return ((x << 23) | (x >> 41)) & _U64


def schema_hash(schema_bytes: bytes) -> int:
    """The hash of a schema's bytes: how a client tells whether the schema a service publishes is the one it has."""
    h = 0xCBF2_9CE4_8422_2325       # FNV-1a, 64 bits, folded: an identity check, not a digest
    for byte in schema_bytes:
        h = ((h ^ byte) * 0x0000_0100_0000_01B3) & _U64
    return (h ^ (h >> 32)) & 0xFFFF_FFFF


# ── Errors ───────────────────────────────────────────────────────────────────

class PqlError(PsioError):
    """Base of what this module raises (with :class:`GraphqlParseError` from :func:`parse_graphql`)."""

    kind = "pql"


class PqlSchemaError(PqlError, ValueError):
    """Bytes that are not a published schema."""


class PqlCompileError(PqlError, ValueError):
    """The query does not compile against the schema: ``message`` and where in the text (``line``, ``column``).

    A document that does not parse is this error too, its ``__cause__`` the :class:`GraphqlParseError`.
    ``str(error)`` is the reference's text: ``"<message> (line L, column C)"``.
    """

    def __init__(self, message: str, pos: Pos = Pos(1, 1)) -> None:
        super().__init__(f"{message} (line {pos.line}, column {pos.column})")
        self.message = message
        self.pos = pos
        self.line = pos.line
        self.column = pos.column


class PqlRequestError(PqlError, ValueError):
    """The values given for a prepared query's parameters cannot be sent: a required one is missing, null for
    one that is not nullable, a value that is not of the parameter's type, or more bytes than a request carries."""


class PqlAnswerError(PqlError, ValueError):
    """An answer that cannot be read: not a pql response, or data that is not a value of the response type."""


def _error(pos: Pos, message: str) -> NoReturn:
    raise PqlCompileError(message, pos)


# ── The published schema (schema.rs) ─────────────────────────────────────────

def _object(**members: Any) -> Dict[str, Any]:
    return {"Object": members}


# GqlSchema and its records, as Schema IR, beside the IR of psio::Schema itself.
_GQL_TYPES: Dict[str, Any] = dict(_ir.META_SCHEMA)
_GQL_TYPES.update({
    "FieldType": {"Variant": {
        "Leaf": _object(name=_ir.STRING, wire="AnyType"),
        "Object": _ir.U32,
        "Union": _ir.U32,
        "Option": _ir.custom_of("FieldType", "box"),
        "List": _ir.custom_of("FieldType", "box"),
    }},
    "Arg": _object(name=_ir.STRING, ty="AnyType", type_name=_ir.STRING, optional=_ir.BOOL),
    "Field": _object(name=_ir.STRING, ty="FieldType", args=_ir.list_of("Arg"), signature=_ir.U64),
    "ObjectType": _object(name=_ir.STRING, slots=_ir.list_of(_ir.option_of("Field"))),
    "UnionType": _object(name=_ir.STRING, members=_ir.list_of(_ir.U32)),
    "GqlSchema": _object(ir="Schema", objects=_ir.list_of("ObjectType"), unions=_ir.list_of("UnionType"),
                         query=_ir.U32, mutation=_ir.option_of(_ir.U32), string="AnyType"),
    "FieldError": _object(message=_ir.STRING, path=_ir.list_of(_ir.U32)),
})

_codecs: Optional[Tuple[SchemaType, SchemaType]] = None


def _gql_codecs() -> Tuple[SchemaType, SchemaType]:
    """The codecs of ``GqlSchema`` and of ``Vec<FieldError>``."""
    global _codecs
    if _codecs is None:
        schema = Schema(_GQL_TYPES)
        _codecs = (schema.type("GqlSchema"), schema.type(_ir.list_of("FieldError")))
    return _codecs


@dataclass(frozen=True)
class FieldType:
    """What a field holds.

    ``kind`` is ``leaf`` (``name``: its GraphQL scalar name, ``wire``: its
    Schema IR type), ``object`` / ``union`` (``index`` into the schema's
    ``objects`` / ``unions``), ``option`` or ``list`` (``inner``).
    """

    kind: str
    name: Optional[str] = None
    wire: Any = None
    index: Optional[int] = None
    inner: Optional["FieldType"] = None


@dataclass(frozen=True)
class Arg:
    name: str
    #: The wire type of the value (of the inner value when ``optional``): a Schema IR type.
    ty: Any
    #: The GraphQL type of the value, without the outer ``!``.
    type_name: str
    #: May be left out or null.
    optional: bool


@dataclass(frozen=True)
class Field:
    name: str
    ty: FieldType
    args: Tuple[Arg, ...]
    #: What a query that uses the field folds into its signature.
    signature: int


@dataclass(frozen=True)
class ObjectType:
    name: str
    #: By slot; ``None``: a hidden slot.
    slots: Tuple[Optional[Field], ...]

    def field(self, name: str) -> Optional[Tuple[int, Field]]:
        """The slot and the field named ``name``."""
        for slot, f in enumerate(self.slots):
            if f is not None and f.name == name:
                return slot, f
        return None


@dataclass(frozen=True)
class UnionType:
    name: str
    #: The member object types, by the index a response carries.
    members: Tuple[int, ...]


class PqlSchema:
    """A service's published schema (Rust ``GqlSchema``): what a client needs to compile queries and read answers."""

    def __init__(self, value: Mapping[str, Any], data: Optional[bytes] = None) -> None:
        #: The decoded ``GqlSchema`` value in this package's dynamic model (``to_bytes`` writes it back).
        self.value = value
        try:
            #: The named wire types the leaves and arguments refer to.
            self.ir = Schema(value["ir"])
            self.objects: Tuple[ObjectType, ...] = tuple(
                ObjectType(o["name"], tuple(None if f is None else _field(f) for f in o["slots"]))
                for o in value["objects"])
            self.unions: Tuple[UnionType, ...] = tuple(
                UnionType(u["name"], tuple(u["members"])) for u in value["unions"])
            #: The query root, an index into ``objects``.
            self.query: int = value["query"]
            #: The mutation root, when the service has one.
            self.mutation: Optional[int] = value["mutation"]
            #: The wire type of ``String`` (what ``__typename`` is).
            self.string: Any = value["string"]
        except PsioError as e:
            raise PqlSchemaError(f"pql schema: {e}") from e
        except (KeyError, TypeError, AttributeError) as e:
            raise PqlSchemaError("pql schema: not a GqlSchema value") from e
        self._check()
        self._data = data
        self._derived: Optional[Tuple[Any, Schema]] = None

    def _check(self) -> None:
        """Every index the compiler follows is in range (the reference indexes unchecked)."""
        n_objects, n_unions = len(self.objects), len(self.unions)

        # (The counts are the ones a query can address, as the Rust and C++ clients check them: 12 bits
        # of slot, 5 of argument index, 8 of union member, 64 levels of option and list.)
        count = "pql schema: a count is more than a query can address"

        def composite(ty: FieldType) -> None:
            depth = 0
            while ty.kind in ("option", "list"):
                assert ty.inner is not None
                if depth >= 64:
                    raise PqlSchemaError(count)
                depth += 1
                ty = ty.inner
            if ty.kind == "object" and not ty.index < n_objects:    # type: ignore[operator]
                raise PqlSchemaError("pql schema: a field refers to an object type that is not there")
            if ty.kind == "union" and not ty.index < n_unions:      # type: ignore[operator]
                raise PqlSchemaError("pql schema: a field refers to a union type that is not there")

        roots = [self.query] + ([] if self.mutation is None else [self.mutation])
        if any(not root < n_objects for root in roots):
            raise PqlSchemaError("pql schema: a root is not an object type of the schema")
        for u in self.unions:
            if len(u.members) > 255:
                raise PqlSchemaError(count)
            if any(not m < n_objects for m in u.members):
                raise PqlSchemaError("pql schema: a union member is not an object type of the schema")
        for o in self.objects:
            if len(o.slots) > 0x0FFF:
                raise PqlSchemaError(count)
            for f in o.slots:
                if f is not None:
                    if len(f.args) > 32:
                        raise PqlSchemaError(count)
                    composite(f.ty)

    def to_bytes(self) -> bytes:
        """The schema as the bytes a service publishes."""
        return _gql_codecs()[0].to_pssz(self.value)

    @property
    def hash(self) -> int:
        """:func:`schema_hash` of the published bytes."""
        if self._data is None:
            self._data = self.to_bytes()
        return schema_hash(self._data)

    def wire_schema(self, handlers: Optional[Mapping[str, Any]] = None) -> Schema:
        """The Schema IR of the wire types, with ``handlers`` for its custom types."""
        if not handlers:
            return self.ir
        held = self._derived
        if held is not None and held[0] is handlers:
            return held[1]
        try:
            derived = self.ir.derive(handlers=handlers)
        except PsioError as e:
            raise PqlError(str(e)) from e
        self._derived = (handlers, derived)
        return derived

    def __repr__(self) -> str:
        return f"PqlSchema(objects={[o.name for o in self.objects]}, unions={[u.name for u in self.unions]})"


def _field_type(v: Any, depth: int = 0) -> FieldType:
    if depth > 64 or not isinstance(v, Variant):
        raise PqlSchemaError("pql schema: a field type is nested too deeply")
    if v.type == "Leaf":
        return FieldType("leaf", name=v.value["name"], wire=v.value["wire"])
    if v.type == "Object":
        return FieldType("object", index=v.value)
    if v.type == "Union":
        return FieldType("union", index=v.value)
    return FieldType("option" if v.type == "Option" else "list", inner=_field_type(v.value, depth + 1))


def _field(f: Mapping[str, Any]) -> Field:
    args = tuple(Arg(a["name"], a["ty"], a["type_name"], a["optional"]) for a in f["args"])
    return Field(f["name"], _field_type(f["ty"]), args, f["signature"])


def load_schema(data: Any) -> PqlSchema:
    """A published schema from its bytes (Rust ``GqlSchema::from_bytes``).  Raises :class:`PqlSchemaError`."""
    if not isinstance(data, (bytes, bytearray, memoryview)):
        raise PqlSchemaError("pql schema: input must be bytes")
    data = bytes(data)
    try:
        value = _gql_codecs()[0].from_pssz(data, reject_unknown=True)
    except PsioError as e:
        raise PqlSchemaError(f"pql schema: {e}") from e
    return PqlSchema(value, data)


# ── Variables ────────────────────────────────────────────────────────────────

_TOO_DEEP = Value("too_deep")


def _float_text(x: float) -> str:
    if x != x or x in (float("inf"), float("-inf")):
        return "null"
    return repr(x)


def _variable_value(v: Any, depth: int = 0) -> Value:
    """A JSON value (as ``json.loads`` gives it) as a GraphQL value."""
    if depth > MAX_DEPTH + 1:
        return _TOO_DEEP       # reported where the value is used, as the reference does
    if isinstance(v, Value):
        return v
    if v is None:
        return Value("null")
    if v is True or v is False:
        return Value("boolean", v)
    if isinstance(v, int):
        return Value("int", str(v))
    if isinstance(v, float):
        return Value("float", _float_text(v))
    if isinstance(v, str):
        return Value("string", v)
    if isinstance(v, (list, tuple)):
        return Value("list", tuple(_variable_value(x, depth + 1) for x in v))
    if isinstance(v, Mapping):
        return Value("object", tuple((str(k), _variable_value(x, depth + 1)) for k, x in v.items()))
    raise PqlCompileError(f"A variable holds a {type(v).__name__}, which is not a JSON value.")


def variables_from_json(text: Any) -> Dict[str, Value]:
    """The ``variables`` object of a GraphQL request, from its JSON text.  Raises :class:`PqlCompileError`."""
    try:
        if isinstance(text, (bytes, bytearray, memoryview)):
            text = bytes(text).decode("utf-8")
        parsed = _pyjson.loads(text)
    except RecursionError:
        raise PqlCompileError("variables: nested too deeply") from None
    except (ValueError, TypeError) as e:
        raise PqlCompileError(f"variables: {e}") from None
    if parsed is None:
        return {}
    if not isinstance(parsed, dict):
        raise PqlCompileError("variables must be a JSON object")
    return {name: _variable_value(v) for name, v in parsed.items()}


def _variables(variables: Any) -> Dict[str, Value]:
    if variables is None:
        return {}
    if isinstance(variables, (str, bytes, bytearray, memoryview)):
        return variables_from_json(variables)
    if isinstance(variables, Mapping):
        return {str(name): _variable_value(v) for name, v in variables.items()}
    raise PqlCompileError("variables must be a JSON object")


# ── The compiler (compile.rs) ────────────────────────────────────────────────

def _json_string(text: str, out: List[str]) -> None:
    out.append('"')
    for c in text:
        if c == '"':
            out.append('\\"')
        elif c == "\\":
            out.append("\\\\")
        elif c == "\n":
            out.append("\\n")
        elif c == "\r":
            out.append("\\r")
        elif c == "\t":
            out.append("\\t")
        elif c < " ":
            out.append("\\u%04x" % ord(c))
        else:
            out.append(c)
    out.append('"')


def _composite_of(ty: FieldType) -> Optional[Tuple[str, int]]:
    while ty.kind in ("option", "list"):
        assert ty.inner is not None
        ty = ty.inner
    if ty.kind == "leaf":
        return None
    assert ty.index is not None
    return ty.kind, ty.index


def _beyond_i_json(text: str) -> bool:
    """An integer literal I-JSON writes as a string: beyond +-(2^53 - 1)."""
    if len(text.lstrip("-")) <= 15:
        return False
    try:
        return abs(int(text)) > _I_JSON_MAX
    except ValueError:      # more digits than int() converts: certainly beyond
        return True


class _Collected:
    """One field of a selection set after fragments are expanded and fields with one response key are merged."""

    __slots__ = ("key", "field", "sets")

    def __init__(self, key: str, field: AstField, sets: List[Sequence[Selection]]) -> None:
        self.key = key
        self.field = field
        self.sets = sets


def _schema_types(schema: "PqlSchema") -> Dict[str, Any]:
    return {m["name"]: m["type"] for m in reversed(schema.ir.ir["types"])}


def _wire_int_bits(types: Mapping[str, Any], ty: Any) -> Optional[int]:
    """The bits of the integer ``ty`` is on the wire (Rust ``Schema::wire``), or ``None`` for anything else."""
    for _ in range(4 * len(types) + 65):
        value = ty.get("value") if isinstance(ty, Mapping) else None
        if not isinstance(value, Variant):
            return None
        kind, body = value.type, value.value
        if kind == "Type":
            ty = types.get(body["type"])
        elif kind == "Enum" or (kind == "Custom" and body["id"] not in WIRE_CUSTOM_IDS):
            ty = body["type"]
        elif kind == "Int":
            return int(body["bits"])
        else:
            return None
    return None


def _wire_small_max(types: Mapping[str, Any], ty: Any) -> int:
    """The largest integer written in an argument unit for ``ty``: 127 for a signed 8-bit type."""
    for _ in range(4 * len(types) + 65):
        value = ty.get("value") if isinstance(ty, Mapping) else None
        if not isinstance(value, Variant):
            return 255
        kind, body = value.type, value.value
        if kind == "Type":
            ty = types.get(body["type"])
        elif kind == "Enum" or (kind == "Custom" and body["id"] not in WIRE_CUSTOM_IDS):
            ty = body["type"]
        elif kind == "Int":
            return 127 if int(body["bits"]) == 8 and body["isSigned"] else 255
        else:
            return 255
    return 255


#: The most selections a query may have once its fragments are expanded (Rust ``MAX_SELECTIONS``).
MAX_SELECTIONS = 1_000_000

#: What a client is told when a request is asked for of a query with parameters and no values: every client
#: says it in these words.
NEEDS_VALUES = "the query has parameters: a request needs their values"


def _ir_node(types: Mapping[str, Any], ty: Any) -> Optional[Tuple[str, Any]]:
    """``ty`` through its aliases: the kind and the body of the node it names, or ``None``."""
    for _ in range(len(types) + 1):
        value = ty.get("value") if isinstance(ty, Mapping) else None
        if not isinstance(value, Variant):
            return None
        if value.type != "Type":
            return value.type, value.value
        ty = types.get(value.value["type"])
    return None


def _unknown_member(types: Mapping[str, Any], ty: Any, value: Optional[Value],
                    variable: Callable[[str], Optional[Value]], depth: int = 0) -> Optional[str]:
    """The name of a member that an input object in ``value`` has and its type does not, if there is one
    (Rust ``unknown_member``).  The JSON a value is encoded from is read as any JSON record is — unknown names
    are skipped — and a request must not carry what the service would not be told of, so the compiler looks
    first.  ``variable`` gives the value of a variable inside ``value``.  A value that is not of the type's
    shape is the encoder's to refuse."""
    if depth > 2 * MAX_DEPTH or value is None or value is _TOO_DEEP:
        return None
    if value.kind == "variable":
        value = variable(value.value)
        if value is None or value is _TOO_DEEP:
            return None
    node = _ir_node(types, ty)
    if node is None:
        return None
    kind, body = node
    if kind == "Option" or (kind == "Custom" and body["id"] == "box"):
        return _unknown_member(types, body["type"], value, variable, depth + 1)
    if kind in ("Struct", "Object") and value.kind == "object":
        members = {m["name"]: m["type"] for m in body["members"]}
        for name, item in value.value:
            if name not in members:
                return str(name)
            found = _unknown_member(types, members[name], item, variable, depth + 1)
            if found is not None:
                return found
        return None
    if value.kind == "list":
        if kind in ("List", "BoundedList", "Array"):
            element = body["type"]
            for item in value.value:
                found = _unknown_member(types, element, item, variable, depth + 1)
                if found is not None:
                    return found
        elif kind == "Tuple":
            for member, item in zip(body["members"], value.value):
                found = _unknown_member(types, member, item, variable, depth + 1)
                if found is not None:
                    return found
    return None


def _type_text(ty: TypeExpr) -> str:
    """A variable's declared type as text: ``[String!]!``."""
    if ty.kind == "named":
        return str(ty.of)
    if ty.kind == "list":
        return "[" + _type_text(ty.of) + "]"
    return _type_text(ty.of) + "!"


def _default_of(default: Optional[Value]) -> Optional[Value]:
    """A variable's default; ``= null`` is no default."""
    return None if default is None or default.kind == "null" else default


class _Use:
    """A parameter, from its first use."""

    __slots__ = ("arg", "default", "optional")

    def __init__(self, arg: Arg, default: Optional[int], optional: bool) -> None:
        self.arg = arg
        #: The heap offset of its default.
        self.default = default
        #: Every argument it is given to may be null.
        self.optional = optional


class _Compiler:
    def __init__(self, schema: PqlSchema, doc: Document, operation: Operation, variables: Dict[str, Value],
                 handlers: Optional[Mapping[str, Any]], prepare: bool = False) -> None:
        self.schema = schema
        self.wire = schema.wire_schema(handlers)
        self.types = _schema_types(schema)
        self.doc = doc
        self.operation = operation
        self.variables = variables
        self.units: List[int] = []
        self.heap = bytearray()
        self.keys: List[str] = []
        self.field_units: List[int] = []
        self.positions: List[Pos] = []
        self.signature = SIGNATURE_START
        #: Selections visited so far: fragments that spread fragments can make a short text expand without bound.
        self.visited = 0
        #: Preparing: a variable ``variables`` has no value for is a parameter, and its value is each request's.
        self.prepare = prepare
        #: Preparing: per variable definition, what its uses as a parameter have said of it so far.
        self.uses: List[Optional[_Use]] = [None] * len(operation.variables)
        #: Preparing: the argument units that name a parameter, and the definition each names (numbered once
        #: it is known which are used).
        self.parameter_units: List[Tuple[int, int]] = []

    def parameter(self, name: str) -> Optional[int]:
        """Preparing: the definition of the variable ``name`` when it is a parameter (it is defined, and was
        given no value to compile in)."""
        if not self.prepare or name in self.variables:
            return None
        for index, definition in enumerate(self.operation.variables):
            if definition.name == name:
                return index
        return None

    def visit(self) -> None:
        self.visited += 1
        if self.visited > MAX_SELECTIONS:
            _error(self.operation.pos, "The query is too large.")

    def declared(self, definition: int, arg: Arg, field: AstField) -> Optional[Value]:
        """A variable given to an argument as its whole value: its declared type must be the argument's (the
        outer ``!`` aside), and one that may be null needs a default to feed a required argument.  This is
        asked whether the variable's value is compiled in or is each request's, so a text is refused the same
        way whichever is done with it.  Returns the default, when it is one that counts."""
        variable = self.operation.variables[definition]
        required = variable.ty.kind == "non_null"
        text = _type_text(variable.ty.of if required else variable.ty)
        if text != arg.type_name.replace(" ", ""):
            _error(field.pos, f'Variable "${variable.name}" is declared "{text}" and argument "{arg.name}" of field '
                              f'"{field.name}" takes "{arg.type_name}".')
        default = _default_of(variable.default)
        if not arg.optional and not required and default is None:
            _error(field.pos, f'Variable "${variable.name}" may be null and argument "{arg.name}" of field '
                              f'"{field.name}" is required: declare it "{text}!" or give it a default.')
        return default

    def parameter_unit(self, definition: int, arg: Arg, field: AstField) -> None:
        """The use of parameter ``definition`` as the argument ``arg`` (the parameter is numbered when the
        query is whole).  Its first use says what type it has and puts its default in the heap; every other
        use must be at that type."""
        variable = self.operation.variables[definition]
        default = self.declared(definition, arg, field)
        first = self.uses[definition]
        if first is None:
            at = None
            if default is not None:
                try:
                    codec = self.wire.type(arg.ty)
                except PsioError as e:
                    _error(field.pos, str(e))
                at = self.heap_value(field, arg, codec, default)
            self.uses[definition] = _Use(arg, at, arg.optional)
        elif first.arg.ty != arg.ty:
            _error(field.pos, f'Variable "${variable.name}" is given to arguments of different types '
                              f'("{first.arg.name}" and "{arg.name}"): a parameter has one.')
        else:
            first.optional = first.optional and arg.optional
        self.parameter_units.append((len(self.units), definition))

    def variable(self, name: str, pos: Pos) -> Optional[Value]:
        """A variable's value: what the request gives, else the definition's default.  ``None``: defined, with neither."""
        for definition in self.operation.variables:
            if definition.name == name:
                given = self.variables.get(name)
                return given if given is not None else definition.default
        _error(pos, f'Variable "${name}" is not defined.')

    def variable_value(self, name: str) -> Optional[Value]:
        """The value of a variable inside a value that was written as JSON already (so it is defined)."""
        given = self.variables.get(name)
        if given is not None:
            return given
        for definition in self.operation.variables:
            if definition.name == name:
                return definition.default
        return None

    def json(self, value: Value, pos: Pos, depth: int, out: List[str]) -> None:
        """``value`` as JSON text, variables substituted."""
        if depth > MAX_DEPTH or value is _TOO_DEEP:
            _error(pos, "The value is nested too deeply.")
        kind, v = value.kind, value.value
        if kind == "variable":
            if self.prepare and self.parameter(v) is not None:
                _error(pos, f'Variable "${v}" is inside a list or an input object: a parameter is a whole argument '
                            "value. Give it a value when the query is prepared, or pass the whole argument as one "
                            "variable.")
            inner = self.variable(v, pos)
            if inner is None:
                out.append("null")
            else:
                self.json(inner, pos, depth + 1, out)
        elif kind == "int":
            # I-JSON writes an integer beyond 2^53 - 1 as a string; GraphQL has it as a plain integer literal.
            if _beyond_i_json(v):
                _json_string(v, out)
            else:
                out.append(v)
        elif kind == "float":
            out.append(v)
        elif kind in ("string", "enum"):
            _json_string(v, out)
        elif kind == "boolean":
            out.append("true" if v else "false")
        elif kind == "null":
            out.append("null")
        elif kind == "list":
            out.append("[")
            for i, item in enumerate(v):
                if i > 0:
                    out.append(",")
                self.json(item, pos, depth + 1, out)
            out.append("]")
        else:
            out.append("{")
            for i, (name, item) in enumerate(v):
                if i > 0:
                    out.append(",")
                _json_string(name, out)
                out.append(":")
                self.json(item, pos, depth + 1, out)
            out.append("}")

    def included(self, directives: Sequence[Directive]) -> bool:
        """Whether ``@skip`` / ``@include`` keep a selection."""
        for directive in directives:
            if directive.name == "skip":
                skip = True
            elif directive.name == "include":
                skip = False
            else:
                _error(directive.pos, f'Unknown directive "@{directive.name}".')
            condition: Optional[Value] = None
            for name, value in directive.arguments:
                if name == "if":
                    condition = value
                    break
            else:
                _error(directive.pos, f'Directive "@{directive.name}" needs the argument "if".')
            assert condition is not None
            if condition.kind == "variable":
                if self.prepare and self.parameter(condition.value) is not None:
                    _error(directive.pos, f'Variable "${condition.value}" decides what is selected, and so the type '
                                          "of the answer: it cannot be a parameter. Give it a value when the query "
                                          "is prepared.")
                condition = self.variable(condition.value, directive.pos)
            if condition is None or condition.kind != "boolean":
                _error(directive.pos, f'Directive "@{directive.name}" needs a Boolean "if".')
            if condition.value == skip:
                return False
        return True

    def fragment(self, name: str, pos: Pos, spreading: List[str]) -> Any:
        for fragment in self.doc.fragments:
            if fragment.name == name:
                break
        else:
            _error(pos, f'Unknown fragment "{name}".')
        if name in spreading or len(spreading) > MAX_DEPTH:
            _error(pos, f'Fragment "{name}" spreads itself.')
        return fragment

    def collect(self, obj: ObjectType, selections: Sequence[Selection], spreading: List[str],
                out: List[_Collected]) -> None:
        for selection in selections:
            self.visit()
            if isinstance(selection, AstField):
                field = selection
                if not self.included(field.directives):
                    continue
                key = field.alias if field.alias is not None else field.name
                for existing in out:
                    if existing.key == key:
                        if existing.field.name != field.name or existing.field.arguments != field.arguments:
                            _error(field.pos, f'Fields "{key}" conflict: they select different fields or arguments.')
                        existing.sets.append(field.selection)
                        break
                else:
                    out.append(_Collected(key, field, [field.selection]))
            elif isinstance(selection, FragmentSpread):
                name, pos = selection.name, selection.pos
                if not self.included(selection.directives):
                    continue
                fragment = self.fragment(name, pos, spreading)
                if fragment.type_condition != obj.name:
                    _error(pos, f'Fragment "{name}" is on "{fragment.type_condition}" and cannot be spread on '
                                f'"{obj.name}".')
                if not self.included(fragment.directives):
                    continue
                spreading.append(name)
                self.collect(obj, fragment.selection, spreading, out)
                spreading.pop()
            else:
                if not self.included(selection.directives):
                    continue
                on = selection.type_condition
                if on is not None and on != obj.name:
                    _error(selection.pos, f'A fragment on "{on}" cannot be spread on "{obj.name}".')
                self.collect(obj, selection.selection, spreading, out)

    def union_members(self, union_index: int, selections: Sequence[Selection], spreading: List[str],
                      out: List[List[Sequence[Selection]]]) -> None:
        """The selections on a union, sorted by the member they apply to: fragments on a member type, fragments
        on the union itself, and ``__typename``, which applies to every member."""
        schema = self.schema
        union = schema.unions[union_index]
        for selection in selections:
            self.visit()
            directives: Sequence[Directive]
            if isinstance(selection, AstField):
                if selection.name == "__typename":
                    if self.included(selection.directives):
                        for members in out:
                            members.append([selection])
                    continue
                _error(selection.pos, f'Field "{selection.name}" cannot be selected on the union "{union.name}": '
                                      "select it in a fragment on a member type.")
            elif isinstance(selection, FragmentSpread):
                name, pos = selection.name, selection.pos
                fragment = self.fragment(name, pos, spreading)
                if not self.included(selection.directives) or not self.included(fragment.directives):
                    continue
                if fragment.type_condition == union.name:
                    spreading.append(name)
                    self.union_members(union_index, fragment.selection, spreading, out)
                    spreading.pop()
                    continue
                condition, directives, inner = fragment.type_condition, (), fragment.selection
            else:
                condition, directives, inner, pos = (selection.type_condition, selection.directives,
                                                     selection.selection, selection.pos)
            if not self.included(directives):
                continue
            if condition is None or condition == union.name:
                self.union_members(union_index, inner, spreading, out)
                continue
            for index, member in enumerate(union.members):
                if schema.objects[member].name == condition:
                    out[index].append(inner)
                    break
            else:
                _error(pos, f'"{condition}" is not a member of the union "{union.name}".')

    def union(self, union_index: int, sets: Sequence[Sequence[Selection]], pos: Pos, depth: int) -> None:
        if depth > MAX_DEPTH:
            _error(pos, "Selection sets are nested too deeply.")
        union = self.schema.unions[union_index]
        members: List[List[Sequence[Selection]]] = [[] for _ in union.members]
        for selections in sets:
            self.union_members(union_index, selections, [], members)
        if not any(members):
            _error(pos, f'Nothing is selected on "{union.name}".')
        units = self.units
        for index, lists in enumerate(members):
            if not lists:
                continue
            self.signature = fold(self.signature, member_signature(index))
            units.append((ON | index) & 0xFFFF)
            length_at = len(units)
            units.append(0)
            self.set(union.members[index], lists, pos, depth)
            length = len(units) - length_at - 1
            if length > 0xFFFF:
                _error(pos, "The query is too large.")
            units[length_at] = length

    def wire_int_bits(self, ty: Any) -> Optional[int]:
        return _wire_int_bits(self.types, ty)


    def argument(self, field: AstField, arg: Arg, value: Value, head: int) -> None:
        units = self.units
        try:
            codec = self.wire.type(arg.ty)
        except PsioError as e:
            _error(field.pos, str(e))
        # A small non-negative integer for an integer type: in the unit.
        if value.kind == "int":
            text = value.value
            bits = self.wire_int_bits(arg.ty)
            if bits is not None and 8 <= bits <= 64 and text.isascii() and text.isdigit() and len(text) <= 3 \
                    and int(text) <= _wire_small_max(self.types, arg.ty):
                units.append(head | int(text))
                return
        at = self.heap_value(field, arg, codec, value)
        units.append(head | 1 << 8)
        units.append(at)

    def heap_value(self, field: AstField, arg: Arg, codec: SchemaType, value: Value) -> int:
        """Puts ``value``, the PSSZ of the type of ``arg``, in the heap — as it is when the type has a fixed
        size, else after its byte count — and returns its offset."""
        out: List[str] = []
        self.json(value, field.pos, 0, out)
        text = "".join(out)
        unknown = _unknown_member(self.types, arg.ty, value, self.variable_value)
        if unknown is not None:
            _error(field.pos, f'Argument "{arg.name}" of field "{field.name}" has a member "{unknown}" that its '
                              "type does not have.")
        try:
            encoded = codec.json_to_pssz(text, "ijson")
        except (PsioError, UnicodeError, RecursionError):
            _error(field.pos, f'Argument "{arg.name}" of field "{field.name}" has an invalid value: {text}')
        at = len(self.heap)
        try:
            fixed = codec.fixed_size is not None
        except PsioError as e:
            _error(field.pos, str(e))
        if not fixed:
            if len(encoded) > 0xFFFF:
                _error(field.pos, f'Argument "{arg.name}" is too large.')
            self.heap += len(encoded).to_bytes(2, "little")
        self.heap += encoded
        if at > 0xFFFF or len(self.heap) > 0xFFFF:
            _error(field.pos, "The query's arguments are too large.")
        return at

    def set(self, object_index: int, sets: Sequence[Sequence[Selection]], pos: Pos, depth: int) -> None:
        if depth > MAX_DEPTH:
            _error(pos, "Selection sets are nested too deeply.")
        obj = self.schema.objects[object_index]
        collected: List[_Collected] = []
        for selections in sets:
            self.collect(obj, selections, [], collected)
        if not collected:
            _error(pos, f'Nothing is selected on "{obj.name}".')
        units = self.units
        for item in collected:
            field = item.field
            selects = any(item.sets)
            if field.name == "__typename":
                if field.arguments or selects:
                    _error(field.pos, '"__typename" takes no arguments and has no subfields.')
                self.signature = fold(self.signature, TYPENAME_SIGNATURE)
                self.field_units.append(len(units))
                self.positions.append(field.pos)
                units.append(TYPENAME)
                self.keys.append(item.key)
                continue
            if field.name.startswith("__"):
                _error(field.pos, f'"{field.name}" is answered from the schema, not by the service (see introspection).')
            found = obj.field(field.name)
            if found is None:
                _error(field.pos, f'Cannot query field "{field.name}" on type "{obj.name}".')
            slot, described = found
            child = _composite_of(described.ty)
            if child is not None and not selects:
                _error(field.pos, f'Field "{field.name}" needs a selection of subfields.')
            if child is None and selects:
                _error(field.pos, f'Field "{field.name}" has no subfields to select.')

            # The arguments that are given, by parameter index: null (``None``), a value, or (preparing) the
            # variable definition whose value each request gives (an ``int``).
            given: List[Tuple[int, Any]] = []
            for name, value in field.arguments:
                for index, arg in enumerate(described.args):
                    if arg.name == name:
                        break
                else:
                    _error(field.pos, f'Unknown argument "{name}" on field "{field.name}".')
                if any(i == index for i, _ in given):
                    _error(field.pos, f'Argument "{name}" is given twice.')
                actual: Optional[Value] = value
                if value.kind == "variable":
                    definition = self.parameter(value.value) if self.prepare else None
                    if definition is not None:
                        given.append((index, definition))
                        continue
                    actual = self.variable(value.value, field.pos)
                    # Its value is compiled in; its declaration is held to what a parameter's is.
                    for number, defined in enumerate(self.operation.variables):
                        if defined.name == value.value:
                            self.declared(number, arg, field)
                            break
                if actual is None:
                    pass        # a variable with no value: the argument is not given
                elif actual.kind == "null":
                    given.append((index, None))
                else:
                    given.append((index, actual))
            for index, arg in enumerate(described.args):
                # (Whether a parameter may feed a required argument is asked where its unit is written.)
                if not arg.optional and not any(i == index and v is not None for i, v in given):
                    _error(field.pos, f'Argument "{arg.name}" of field "{field.name}" is required.')
            given.sort(key=lambda entry: entry[0])

            self.signature = fold(self.signature, described.signature)
            self.field_units.append(len(units))
            self.positions.append(field.pos)
            units.append((slot | (SET if child is not None else 0) | (ARGS if given else 0)) & 0xFFFF)
            self.keys.append(item.key)
            length_at = len(units)
            if child is not None:
                units.append(0)
            for n, (index, given_value) in enumerate(given):
                head = ((0x8000 if n + 1 == len(given) else 0) | index << 10) & 0xFFFF
                if given_value is None:
                    units.append(head | 2 << 8)
                elif isinstance(given_value, int):
                    self.parameter_unit(given_value, described.args[index], field)
                    units.append(head | PARAMETER << 8)
                else:
                    self.argument(field, described.args[index], given_value, head)
            if child is not None:
                start = len(units)
                if child[0] == "object":
                    self.set(child[1], item.sets, field.pos, depth + 1)
                else:
                    self.union(child[1], item.sets, field.pos, depth + 1)
                length = len(units) - start
                if length > 0xFFFF:
                    _error(field.pos, "The query is too large.")
                units[length_at] = length


@dataclass(frozen=True)
class Parameter:
    """One parameter of a prepared query (:func:`prepare`): a variable of its text whose value each request gives."""

    #: The variable's name, without the ``$``.
    name: str
    #: The GraphQL type of the arguments it is given to, without the outer ``!`` (``Int``, ``[String!]``).
    type_name: str
    #: The wire type of its value: a Schema IR type.
    ty: Any
    #: Declared non-null (``$id: Int!``): null is not a value of it, and a request must give it one unless it
    #: has a default.
    required: bool
    #: Null is a value a request may give it: it was not declared non-null, and no argument it is given to is
    #: required.
    nullable: bool
    #: The value used by a request that gives none (it is in the query), or ``None``.
    default: Optional[Value] = None

    @property
    def has_default(self) -> bool:
        return self.default is not None


@dataclass(frozen=True)
class PqlQuery:
    """A query ready to send, and what is needed to read its response (Rust ``Query``)."""

    #: The bytes a service executes.
    pql: bytes
    #: The response key of each field unit, in order.
    keys: Tuple[str, ...]
    #: The unit index of each field, in the same order.
    units: Tuple[int, ...]
    #: Where each field is in the query text.
    positions: Tuple[Pos, ...]
    #: The type of the response: a Schema IR type over the schema's wire types.
    response_type: Any
    #: What the query expects of the fields it uses (:func:`fold`): a service whose fields differ does not run it.
    signature: int
    #: The parameters of a prepared query (:func:`prepare`), in the order a request gives their values.
    #: Empty for a query whose arguments are all in it.
    parameters: Tuple[Parameter, ...] = ()
    #: The readers of this query's response data (:func:`read_answer`), newest last: each is
    #: ``(wire schema, plain, transcoder)``.
    _readers: List[Any] = field(default_factory=list, init=False, repr=False, compare=False)
    #: The encoders of this query's parameter values (:func:`prepared_values`), newest last: each is
    #: ``(wire schema, ((codec, fixed), ...))``.
    _packers: List[Any] = field(default_factory=list, init=False, repr=False, compare=False)

    @property
    def request(self) -> bytes:
        """The request body: the signature (u64, little-endian), then the pql.

        A query with parameters has no one request: :func:`prepared_request` makes one from their values
        (and this raises :class:`PqlRequestError`)."""
        if self.parameters or (len(self.pql) > 3 and self.pql[3] != 0):
            raise PqlRequestError(NEEDS_VALUES)
        return self.signature.to_bytes(8, "little") + self.pql


def compile_query(schema: PqlSchema, text: Any, *, operation_name: Optional[str] = None, variables: Any = None,
                  handlers: Optional[Mapping[str, Any]] = None) -> PqlQuery:
    """Compiles GraphQL ``text`` against ``schema`` (Rust ``Query::new``).

    ``text`` is the document, or one already parsed (:func:`parse_graphql`).
    ``operation_name`` names the operation when the document has several.
    ``variables`` is the request's variables: a mapping of JSON values, or
    their JSON text.  ``handlers`` are the handlers of the schema's custom
    scalars (id to :class:`psio.Handler`), for arguments written in their
    text form.

    Raises :class:`PqlCompileError`.
    """
    if isinstance(text, Document):
        doc = text
    else:
        try:
            doc = parse_graphql(text)
        except GraphqlParseError as e:
            raise PqlCompileError(e.message, e.pos) from e
    given = _variables(variables)
    try:
        return _compile(schema, doc, operation_name, given, handlers)
    except RecursionError:      # bounded by MAX_DEPTH everywhere; a small stack is the caller's
        raise PqlCompileError("The query is nested too deeply.") from None


def prepare(schema: PqlSchema, text: Any, bound: Any = None, *, operation_name: Optional[str] = None,
            handlers: Optional[Mapping[str, Any]] = None) -> PqlQuery:
    """Compiles GraphQL ``text`` once, for many requests (Rust ``Query::prepare``; docs/pql.md, section 4).

    A variable that ``bound`` has no value for becomes a *parameter*
    (``query.parameters``), and each request gives its value
    (:func:`prepared_request`) without parsing or compiling anything.
    ``bound`` (as the ``variables`` of :func:`compile_query`) is for the
    variables that cannot be parameters — those ``@skip`` / ``@include`` test,
    those inside a list or an input object — and is usually empty.

    A parameter is a whole argument value.  Its type is that of the argument
    it is given to, which its declaration must name (the outer ``!`` aside);
    given to several, they must have one wire type.  A nullable variable feeds
    a required argument only with a default.  A default is compiled into the
    query.  A variable no argument uses is not a parameter.  A text without
    parameters prepares to the bytes :func:`compile_query` gives.

    Raises :class:`PqlCompileError`.
    """
    if isinstance(text, Document):
        doc = text
    else:
        try:
            doc = parse_graphql(text)
        except GraphqlParseError as e:
            raise PqlCompileError(e.message, e.pos) from e
    given = _variables(bound)
    try:
        return _compile(schema, doc, operation_name, given, handlers, True)
    except RecursionError:
        raise PqlCompileError("The query is nested too deeply.") from None


def _compile(schema: PqlSchema, doc: Document, operation: Optional[str], variables: Dict[str, Value],
             handlers: Optional[Mapping[str, Any]], prepare: bool = False) -> PqlQuery:
    selected: Optional[Operation] = None
    if operation is not None:
        selected = next((o for o in doc.operations if o.name == operation), None)
    elif len(doc.operations) == 1:
        selected = doc.operations[0]
    if selected is None:
        _error(Pos(1, 1), "The document has no operation to run, or several and no name.")
    if selected.kind == "query":
        root, op = schema.query, 0
    elif selected.kind == "mutation":
        if schema.mutation is None:
            _error(selected.pos, "This service has no mutations.")
        root, op = schema.mutation, 1
    else:
        _error(selected.pos, "Subscriptions are not supported.")
    for variable in selected.variables:
        if not prepare and variable.name not in variables and variable.default is None \
                and variable.ty.kind == "non_null":
            _error(variable.pos, f'Variable "${variable.name}" is required.')
    try:
        compiler = _Compiler(schema, doc, selected, variables, handlers, prepare)
    except PqlCompileError:
        raise
    except PsioError as e:
        _error(selected.pos, str(e))
    compiler.set(root, [selected.selection], selected.pos, 0)
    if len(compiler.units) > 0xFFFF:
        _error(selected.pos, "The query is too large.")
    # The parameters: the variables an argument uses, in the order they are defined.  Each use is numbered
    # now that this is known.
    parameters: List[Parameter] = []
    table: List[int] = []
    numbers = [0] * len(selected.variables)
    for definition, (variable, used) in enumerate(zip(selected.variables, compiler.uses)):
        if used is None:
            continue
        numbers[definition] = len(parameters)
        required = variable.ty.kind == "non_null"
        table.append((PARAM_REQUIRED if required else 0) | (PARAM_DEFAULT if used.default is not None else 0))
        table.append(used.default or 0)
        parameters.append(Parameter(variable.name, used.arg.type_name, used.arg.ty, required,
                                    not required and used.optional, _default_of(variable.default)))
    if len(parameters) > MAX_PARAMETERS:
        _error(selected.pos, "The query has more parameters than a query can have (255).")
    units = compiler.units
    for unit_at, definition in compiler.parameter_units:
        units[unit_at] |= numbers[definition]
    pql = bytearray((0x70, 1, op, len(parameters)))
    pql += len(units).to_bytes(2, "little")
    pql += len(compiler.heap).to_bytes(2, "little")
    for unit in units:
        pql += unit.to_bytes(2, "little")
    for unit in table:
        pql += unit.to_bytes(2, "little")
    pql += compiler.heap
    keys = tuple(compiler.keys)
    try:
        response = derive_response(schema, bytes(pql), keys)
    except PqlError as e:
        _error(selected.pos, str(e))
    return PqlQuery(bytes(pql), keys, tuple(compiler.field_units), tuple(compiler.positions), response,
                    compiler.signature, tuple(parameters))


# ── The values of a prepared query's parameters (prepared.rs, `Query::values`) ──

_NOT_GIVEN: Any = object()


def _value_json(value: Value, depth: int, out: List[str]) -> None:
    """A value as JSON text.  A variable has no place in it."""
    if depth > MAX_DEPTH or value is _TOO_DEEP:
        raise PqlRequestError("The value is nested too deeply.")
    kind, v = value.kind, value.value
    if kind == "variable":
        raise PqlRequestError("A variable's value cannot hold a variable.")
    if kind == "int":
        if _beyond_i_json(v):
            _json_string(v, out)
        else:
            out.append(v)
    elif kind == "float":
        out.append(v)
    elif kind in ("string", "enum"):
        _json_string(v, out)
    elif kind == "boolean":
        out.append("true" if v else "false")
    elif kind == "null":
        out.append("null")
    elif kind == "list":
        out.append("[")
        for i, item in enumerate(v):
            if i > 0:
                out.append(",")
            _value_json(item, depth + 1, out)
        out.append("]")
    else:
        out.append("{")
        for i, (name, item) in enumerate(v):
            if i > 0:
                out.append(",")
            _json_string(name, out)
            out.append(":")
            _value_json(item, depth + 1, out)
        out.append("}")


def _packers_of(schema: PqlSchema, query: PqlQuery, handlers: Optional[Mapping[str, Any]]) -> Any:
    """Per parameter of a query, the codec of its wire type and whether that has a fixed size: found once per
    wire schema (the schema under these handlers), so that a request only encodes."""
    wire = schema.wire_schema(handlers)
    packers = query._packers
    for held in reversed(packers):
        if held[0] is wire:
            return held[1]
    made = []
    try:
        for parameter in query.parameters:
            codec = wire.type(parameter.ty)
            made.append((codec, codec.fixed_size is not None))
    except PsioError as e:
        raise PqlRequestError(str(e)) from e
    del packers[:-3]
    packers.append((wire, tuple(made)))
    return packers[-1][1]


def _parameter_count(query: PqlQuery) -> int:
    """How many parameters the query's bytes say it has, which must be how many it names."""
    try:
        pql_bytes, parameters = query.pql, query.parameters
        count = pql_bytes[3] if len(pql_bytes) >= 8 else -1
    except (AttributeError, TypeError, IndexError):
        raise PqlRequestError("not a prepared query") from None
    if count != len(parameters):
        raise PqlRequestError("the parameters are not one per parameter of the query")
    return len(parameters)


def prepared_values(schema: PqlSchema, query: PqlQuery, values: Any = None, *,
                    handlers: Optional[Mapping[str, Any]] = None) -> bytes:
    """The parameter values of one request, as the bytes that follow the query in it (Rust ``Query::values``;
    docs/pql.md, section 3.2): a count, one 16-bit offset per parameter, and the values in heap form.

    ``values`` is a mapping of the parameters' names to JSON values, or its
    JSON text.  A name that is not there is a parameter not given (its default
    is used, or the argument is left out); ``None`` is null; anything else is
    encoded as the PSSZ of the parameter's wire type.  Other names are not sent.

    Raises :class:`PqlRequestError` for a required parameter that is not
    given, null for one that is not nullable, a value that is not of the
    parameter's type, and values larger than a request carries (65535 bytes).
    """
    count = _parameter_count(query)
    if values is None:
        values = {}
    elif isinstance(values, (str, bytes, bytearray, memoryview)):
        try:
            values = variables_from_json(values)
        except PqlCompileError as e:
            raise PqlRequestError(e.message) from None
    elif not isinstance(values, Mapping):
        raise PqlRequestError("variables must be a JSON object")
    packers = _packers_of(schema, query, handlers)
    types = _schema_types(schema)
    out = bytearray(2 + 2 * count)
    out[0] = count
    missing = _NOT_GIVEN
    for number, parameter in enumerate(query.parameters):
        given = values.get(parameter.name, missing)
        if given is missing:
            if parameter.required and parameter.default is None:
                raise PqlRequestError(f'Variable "${parameter.name}" is required.')
            continue            # offset 0: not given
        try:
            value = _variable_value(given)
        except PqlCompileError as e:
            raise PqlRequestError(e.message) from None
        except RecursionError:
            raise PqlRequestError("The value is nested too deeply.") from None
        if value.kind == "null":
            if not parameter.nullable:
                raise PqlRequestError(f'Variable "${parameter.name}" cannot be null.')
            out[2 + 2 * number] = 1
            continue
        text_parts: List[str] = []
        _value_json(value, 0, text_parts)
        text = "".join(text_parts)
        unknown = _unknown_member(types, parameter.ty, value, lambda _name: None)
        if unknown is not None:
            raise PqlRequestError(f'Variable "${parameter.name}" has a member "{unknown}" that its type does not '
                                  "have.")
        codec, fixed = packers[number]
        try:
            encoded = codec.json_to_pssz(text, "ijson")
        except (PsioError, UnicodeError, RecursionError):
            raise PqlRequestError(f'Variable "${parameter.name}" has an invalid value: {text}') from None
        at = len(out)
        if at > MAX_VALUE_BYTES or len(encoded) > MAX_VALUE_BYTES:
            raise PqlRequestError("the parameter values are larger than a request can carry")
        out[2 + 2 * number] = at & 0xFF
        out[3 + 2 * number] = at >> 8
        if not fixed:
            out += len(encoded).to_bytes(2, "little")
        out += encoded
    if len(out) > MAX_VALUE_BYTES:
        raise PqlRequestError("the parameter values are larger than a request can carry")
    return bytes(out)


def prepared_request(schema: PqlSchema, query: PqlQuery, values: Any = None, *,
                     handlers: Optional[Mapping[str, Any]] = None) -> bytes:
    """The request body for one call of a prepared query (Rust ``Query::request``): its signature, the query,
    and the values of its parameters (:func:`prepared_values`; nothing for a query without parameters).
    Nothing is parsed or compiled.  Raises :class:`PqlRequestError`."""
    if not _parameter_count(query):
        return query.request
    return query.signature.to_bytes(8, "little") + query.pql + prepared_values(schema, query, values,
                                                                              handlers=handlers)


# ── The response type ────────────────────────────────────────────────────────

def _any_type(kind: str, body: Any) -> Dict[str, Any]:
    return {"value": Variant(kind, body)}


def _member(name: str, ty: Any) -> Dict[str, Any]:
    return {"name": name, "type": ty, "attributes": []}


class _Walk:
    def __init__(self, schema: PqlSchema, units: bytes, keys: Sequence[str], parameters: int = 0) -> None:
        self.schema = schema
        self.units = units
        self.count = len(units) // 2
        self.keys = keys
        self.key = 0
        #: How many parameters the query has: an argument cannot name another.
        self.parameters = parameters

    def unit(self, at: int) -> int:
        if at < 0 or at >= self.count:
            raise PqlError(_MALFORMED_PQL)
        return self.units[2 * at] | self.units[2 * at + 1] << 8

    def next_key(self) -> str:
        if self.key >= len(self.keys):
            raise PqlError("fewer keys than fields")
        self.key += 1
        return self.keys[self.key - 1]

    def ty(self, ty: FieldType, begin: int, end: int, depth: int) -> Any:
        wrappers = []
        while ty.kind in ("option", "list"):
            wrappers.append("Option" if ty.kind == "option" else "List")
            assert ty.inner is not None
            ty = ty.inner
        if ty.kind == "leaf":
            out = ty.wire
        elif ty.kind == "object":
            assert ty.index is not None
            out = self.set(ty.index, begin, end, depth + 1)
        else:
            # One alternative per member type, written bare: the member under its own selection, or an empty record.
            schema = self.schema
            assert ty.index is not None
            if ty.index >= len(schema.unions):
                raise PqlError(_MALFORMED_PQL)
            members = []
            at = begin
            for member, obj in enumerate(schema.unions[ty.index].members):
                if at < end and self.unit(at) & 0x0FFF == member:
                    if self.unit(at) & 0xF000 != ON:
                        raise PqlError(_MALFORMED_PQL)
                    length = self.unit(at + 1)
                    at += 2 + length
                    if at > end:
                        raise PqlError(_MALFORMED_PQL)
                    selected = self.set(obj, at - length, at, depth + 1)
                else:
                    selected = _any_type("Object", {"members": [], "attributes": []})
                if obj >= len(schema.objects):
                    raise PqlError(_MALFORMED_PQL)
                members.append(_member(schema.objects[obj].name, selected))
            if at != end:
                raise PqlError(_MALFORMED_PQL)
            out = _any_type("Variant", {"members": members, "attributes": [{"name": "untagged", "value": None}]})
        for wrapper in reversed(wrappers):
            out = _any_type(wrapper, {"type": out})
        return out

    def set(self, object_index: int, begin: int, end: int, depth: int) -> Any:
        if depth > MAX_DEPTH + 1 or object_index >= len(self.schema.objects):
            raise PqlError(_MALFORMED_PQL)
        obj = self.schema.objects[object_index]
        members = []
        at = begin
        while at < end:
            unit = self.unit(at)
            at += 1
            slot = unit & 0x0FFF
            if slot == TYPENAME:
                members.append(_member(self.next_key(), self.schema.string))
                continue
            field = obj.slots[slot] if slot < len(obj.slots) else None
            if field is None:
                raise PqlError(_MALFORMED_PQL)
            length = 0
            if unit & SET:
                length = self.unit(at)
                at += 1
            if unit & ARGS:
                while True:
                    arg = self.unit(at)
                    at += 2 if (arg >> 8) & 3 == 1 else 1
                    if (arg >> 8) & 3 == PARAMETER and arg & 0xFF >= self.parameters:
                        raise PqlError(_MALFORMED_PQL)      # no such parameter
                    if arg & 0x8000:
                        break
            if at + length > end:
                raise PqlError(_MALFORMED_PQL)
            name = self.next_key()
            ty = self.ty(field.ty, at, at + length, depth)
            at += length
            members.append(_member(name, ty))
        return _any_type("Object", {"members": members, "attributes": []})


def derive_response(schema: PqlSchema, pql: bytes, keys: Sequence[str]) -> Any:
    """The type of the response to ``pql``: each selection set a record whose members are ``keys``, in order.

    Raises :class:`PqlError` (``malformed pql``) for bytes that are not a query of this schema.
    """
    if len(pql) < 8:
        raise PqlError(_MALFORMED_PQL)
    count = pql[4] | pql[5] << 8
    units = pql[8:8 + 2 * count]
    if len(units) != 2 * count or len(pql) < 8 + 2 * count + 4 * pql[3]:
        raise PqlError(_MALFORMED_PQL)
    if pql[2] == 0:
        root = schema.query
    elif pql[2] == 1 and schema.mutation is not None:
        root = schema.mutation
    else:
        raise PqlError(_MALFORMED_PQL)
    try:
        return _Walk(schema, units, keys, pql[3]).set(root, 0, count, 0)
    except RecursionError:
        raise PqlError(_MALFORMED_PQL) from None


# ── Reading the answer ───────────────────────────────────────────────────────

def request_error(message: str) -> str:
    """``{"errors":[{"message":...}]}``: a request that was not run."""
    out = ['{"errors":[{"message":']
    _json_string(message, out)
    out.append("}]}")
    return "".join(out)


def _field_error(query: PqlQuery, error: Mapping[str, Any], out: List[str]) -> None:
    """One field error as GraphQL writes it: the path in response keys, and where the failed field is in the text."""
    out.append('{"message":')
    _json_string(error["message"], out)
    at_of = {unit: at for at, unit in reversed(list(enumerate(query.units)))}
    path = error["path"]
    for seg in reversed(path):
        if seg & INDEX == 0:
            at = at_of.get(seg)
            if at is not None:
                pos = query.positions[at]
                out.append(',"locations":[{"line":%d,"column":%d}]' % (pos.line, pos.column))
            break
    out.append(',"path":[')
    for i, seg in enumerate(path):
        if i > 0:
            out.append(",")
        if seg & INDEX:
            out.append(str(seg & ~INDEX))
        else:
            at = at_of.get(seg)
            _json_string(query.keys[at] if at is not None else "?", out)
    out.append("]}")


def _reader_of(schema: PqlSchema, query: PqlQuery, handlers: Optional[Mapping[str, Any]],
               plain: bool) -> PsszJsonTranscoder:
    """The reader of a query's response data, per wire schema (the schema under these handlers) and text
    format: a transcoder prepared once, so that repeated answers to one query only walk bytes."""
    wire = schema.wire_schema(handlers)
    readers = query._readers
    for held in reversed(readers):
        if held[0] is wire and held[1] is plain:
            return held[2]      # type: ignore[no-any-return]
    reader = PsszJsonTranscoder(wire.type(query.response_type), "json" if plain else "ijson")
    # (a caller that builds its handlers anew for every answer does not grow the list)
    del readers[:-3]
    readers.append((wire, plain, reader))
    return reader


def read_answer(schema: PqlSchema, query: PqlQuery, answer: Any, *, handlers: Optional[Mapping[str, Any]] = None,
                plain: bool = False, limits: Optional[ReadLimits] = None) -> str:
    """The GraphQL response, as JSON text, for what a service answered (Rust ``Query::response_json_as``).

    ``{"data":...}``, with ``"errors":[{"message","locations","path"}]`` when
    fields failed (``"data":null`` when a field that cannot be null failed with
    nothing nullable above it: the answer then has no data bytes), or ``{"errors":[{"message"}]}`` when the query was refused.
    Members are in query order.  A 64-bit integer beyond 2^53 - 1 is a string
    (I-JSON), unless ``plain``: then every integer is a number.

    ``limits``: what reading the answer may do (``psio.ReadLimits``, counted down in the object given).
    An answer and the schema it is read with come from a service the caller does not control, so the
    default limits are on; ``ReadLimits.none()`` for a service that is the caller's own.

    Raises :class:`PqlAnswerError` for an answer that cannot be read; its ``__cause__`` is a
    ``psio.ReadLimitError`` when the answer was refused under the limits.
    """
    if not isinstance(answer, (bytes, bytearray, memoryview)):
        raise PqlAnswerError(_MALFORMED_ANSWER)
    answer = bytes(answer)
    if not answer:
        raise PqlAnswerError(_MALFORMED_ANSWER)
    if answer[0] == 1:
        try:
            return request_error(answer[1:].decode("utf-8"))
        except UnicodeDecodeError:
            raise PqlAnswerError(_MALFORMED_ANSWER) from None
    # Exactly that answer: one byte.
    if answer[0] == OTHER_SCHEMA and len(answer) == 1:
        return request_error(_OTHER_DEFINITIONS)
    if answer[0] != 0 or len(answer) < 5:
        raise PqlAnswerError(_MALFORMED_ANSWER)
    length = int.from_bytes(answer[1:5], "little")
    if 5 + length > len(answer):
        raise PqlAnswerError(_MALFORMED_ANSWER)
    data = answer[5:5 + length]
    try:
        errors = _gql_codecs()[1].from_pssz(answer[5 + length:], reject_unknown=True)
    except PsioError:
        raise PqlAnswerError(_MALFORMED_ANSWER) from None
    try:
        if not data:
            # No data bytes: a field that cannot be null failed with nothing nullable above it, and `data` is
            # null.  (A record is never empty: it has its header.)
            out = ['{"data":', "null"]
        else:
            out = ['{"data":', _reader_of(schema, query, handlers, bool(plain)).to_json(data, limits=limits)]
    except PqlError:
        raise
    except PsioError as e:
        raise PqlAnswerError(str(e)) from e
    except RecursionError:
        raise PqlAnswerError("pssz: max depth exceeded") from None
    if errors:
        out.append(',"errors":[')
        for i, error in enumerate(errors):
            if i > 0:
                out.append(",")
            _field_error(query, error, out)
        out.append("]")
    out.append("}")
    return "".join(out)


# ── The client (service.rs) ──────────────────────────────────────────────────

@dataclass(frozen=True)
class Outcome:
    """What :meth:`PqlClient.try_graphql` has for a query.

    ``compiled``: the query was sent and ``text`` is the GraphQL response.
    Otherwise it does not compile against the service's schema, nothing was
    sent, and ``text`` is the reason.
    """

    compiled: bool
    text: str


class PqlClient:
    """GraphQL text in, GraphQL JSON out, over a transport that carries bytes (Rust ``Client``).

    ``post(kind, body)`` is the transport: ``post("schema", b"")`` returns the
    service's published schema bytes, ``post("query", request)`` sends a
    request body and returns the answer bytes.  What it raises is not caught.

    The client keeps the service's schema once it has it, compiles each query
    against it, and reads the answer.  When the service says the query was
    compiled for other field definitions (it was upgraded), the schema is
    fetched again and the query compiled again, once.

    ``plain``: every 64-bit integer is written as a JSON number (Rust ``Client::plain_json``).

    An introspection query (:func:`is_introspection`) is answered here, from
    the schema (:func:`introspect`): nothing is sent for it but the schema fetch.
    """

    def __init__(self, post: Callable[[str, bytes], bytes], *, plain: bool = False,
                 handlers: Optional[Mapping[str, Any]] = None) -> None:
        self._post = post
        self._plain = plain
        self._handlers = handlers
        self._schema: Optional[PqlSchema] = None

    @property
    def schema(self) -> Optional[PqlSchema]:
        """The schema in use, if one was fetched."""
        return self._schema

    def _fetch(self) -> PqlSchema:
        data = self._post("schema", b"")
        try:
            return load_schema(data)
        except PqlSchemaError as e:
            raise PqlAnswerError(f"the service's schema cannot be read: {e}") from e

    def _is_current(self) -> bool:
        """Whether the schema held is the one the service publishes now.  When it is not, the new one replaces it."""
        fresh = self._fetch()
        current = self._schema is not None and self._schema.hash == fresh.hash
        self._schema = fresh
        return current

    def graphql(self, text: Any, variables: Any = None, *, operation_name: Optional[str] = None,
                handlers: Optional[Mapping[str, Any]] = None) -> str:
        """Runs ``text``.  The result is always a GraphQL response: ``{"data":...}``, with ``"errors"`` when
        fields failed, or ``{"errors":[...]}`` when the query does not compile or the service refused it.
        Raises what the transport raises, and :class:`PqlAnswerError` for an answer that cannot be read."""
        outcome = self.try_graphql(text, variables, operation_name=operation_name, handlers=handlers)
        return outcome.text if outcome.compiled else request_error(outcome.text)

    def try_graphql(self, text: Any, variables: Any = None, *, operation_name: Optional[str] = None,
                    handlers: Optional[Mapping[str, Any]] = None) -> Outcome:
        """:meth:`graphql`, telling a query that does not compile apart from one that was answered: a caller
        with another way to send the text can then use it."""
        handlers = handlers if handlers is not None else self._handlers
        for attempt in range(2):
            if self._schema is None:
                self._schema = self._fetch()
            schema = self._schema
            # A question about the schema is answered from the schema: the service has nothing that could.
            if is_introspection(text):
                return Outcome(True, introspect(schema, text, variables=variables))
            try:
                query = compile_query(schema, text, operation_name=operation_name, variables=variables,
                                      handlers=handlers)
            except PqlCompileError as error:
                # A query that does not compile against a stale schema may compile against the current one:
                # ask before refusing it.
                if attempt == 0 and not self._is_current():
                    continue
                return Outcome(False, str(error))
            answer = bytes(self._post("query", query.request))
            if answer == bytes((OTHER_SCHEMA,)):
                # The service was upgraded since the schema was fetched: get the new one and compile again.
                # If it publishes the schema already held, compiling again would change nothing.
                if attempt == 0 and not self._is_current():
                    continue
                return Outcome(True, request_error(
                    "the service refused the query as compiled for other field definitions than the ones it "
                    "publishes"))
            return Outcome(True, read_answer(schema, query, answer, handlers=handlers, plain=self._plain))
        raise PqlAnswerError("the service's schema changed while the query was being sent")


# ── Introspection (introspection.rs) ─────────────────────────────────────────
#
# A service executes pql and knows no names, so it cannot say what its types
# are called; the client holds the schema and can.  As in the reference, the
# query is compiled against the schema of the introspection types themselves
# (`__Schema`, `__Type`, ...; a stand-in root with `schema_`, `type_` and
# `typename_`), which gives it the compiler's rules and messages.  The
# reference then runs the pql with its service executor; here a small
# evaluator walks the compiled units over nodes that read the `PqlSchema`
# only where the query selects — a `__Type` is a reference (the named type and
# the wrappers around it), so how deep the answer goes is how deep the query
# goes, which the compiler bounds.

_BUILT_IN_SCALARS = ("Int", "Float", "String", "Boolean", "ID")
_INVALID_TYPE = "__Invalid"
#: The name of the stand-in root type.
_ROOT_TYPE = "Query"
_ROOT_FIELDS = {"__schema": "schema_", "__type": "type_", "__typename": "typename_"}
#: How many fragments may spread one another at the root before the document is not an introspection query.
_MAX_SPREADS = 32
_NAME_CHARS = frozenset("_0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ")
_NOT_INTROSPECTION = ('Not an introspection query: one query that selects only "__schema", "__type" or '
                      '"__typename".')

_STRING, _BOOLEAN = "String", "Boolean"
_Q, _SCHEMA, _TYPE, _FIELD, _INPUT, _ENUM, _DIRECTIVE = range(7)
_DEPRECATED = ((("includeDeprecated", _BOOLEAN, True)),)
# Per introspection type: (field, what it holds — a scalar name or an object index —, arguments).
_META_OBJECTS: Tuple[Tuple[str, Tuple[Tuple[Any, ...], ...]], ...] = (
    (_ROOT_TYPE, (("schema_", _SCHEMA, ()), ("type_", _TYPE, (("name", _STRING, False),)),
                  ("typename_", _STRING, ()))),
    ("__Schema", (("description", _STRING, ()), ("types", _TYPE, ()), ("queryType", _TYPE, ()),
                  ("mutationType", _TYPE, ()), ("subscriptionType", _TYPE, ()), ("directives", _DIRECTIVE, ()))),
    ("__Type", (("kind", _STRING, ()), ("name", _STRING, ()), ("description", _STRING, ()),
                ("specifiedByURL", _STRING, ()), ("fields", _FIELD, _DEPRECATED), ("interfaces", _TYPE, ()),
                ("possibleTypes", _TYPE, ()), ("enumValues", _ENUM, _DEPRECATED),
                ("inputFields", _INPUT, _DEPRECATED), ("ofType", _TYPE, ()))),
    ("__Field", (("name", _STRING, ()), ("description", _STRING, ()), ("args", _INPUT, _DEPRECATED),
                 ("type", _TYPE, ()), ("isDeprecated", _BOOLEAN, ()), ("deprecationReason", _STRING, ()))),
    ("__InputValue", (("name", _STRING, ()), ("description", _STRING, ()), ("type", _TYPE, ()),
                      ("defaultValue", _STRING, ()), ("isDeprecated", _BOOLEAN, ()),
                      ("deprecationReason", _STRING, ()))),
    ("__EnumValue", (("name", _STRING, ()), ("description", _STRING, ()), ("isDeprecated", _BOOLEAN, ()),
                     ("deprecationReason", _STRING, ()))),
    ("__Directive", (("name", _STRING, ()), ("description", _STRING, ()), ("locations", _STRING, ()),
                     ("isRepeatable", _BOOLEAN, ()), ("args", _INPUT, _DEPRECATED))),
)

_meta: Optional[Tuple[PqlSchema, SchemaType]] = None


def _meta_schema() -> Tuple[PqlSchema, SchemaType]:
    """The schema of the introspection types (the same for every service), and the codec of a string."""
    global _meta
    if _meta is None:
        def holds(what: Any) -> Variant:
            if isinstance(what, int):
                return Variant("Object", what)
            return Variant("Leaf", {"name": what, "wire": _ir.type_ref(what)})

        objects = [{"name": name, "slots": [
            {"name": field, "ty": holds(what), "signature": 0,
             "args": [{"name": arg, "ty": _ir.type_ref(ty), "type_name": ty, "optional": optional}
                      for arg, ty, optional in args]}
            for field, what, args in fields]} for name, fields in _META_OBJECTS]
        schema = PqlSchema({"ir": {_STRING: _ir.STRING, _BOOLEAN: _ir.BOOL}, "objects": objects, "unions": [],
                            "query": _Q, "mutation": None, "string": _ir.type_ref(_STRING)})
        _meta = (schema, schema.ir.type(_STRING))
    return _meta


# A `__Type` value: (wrappers, outermost first: "NON_NULL" / "LIST"; the named type: ("SCALAR", name),
# ("OBJECT", index) or ("UNION", index)).
_TypeNode = Tuple[Tuple[str, ...], Tuple[str, Any]]


def _type_of_field(ty: FieldType) -> _TypeNode:
    """The type of a field: non-null unless it is an option, and the same for the elements of a list."""
    wrappers: List[str] = []
    nullable = False
    while True:
        if ty.kind == "option":
            nullable = True
        elif ty.kind == "list":
            if not nullable:
                wrappers.append("NON_NULL")
            wrappers.append("LIST")
            nullable = False
        else:
            break
        assert ty.inner is not None
        ty = ty.inner
    if not nullable:
        wrappers.append("NON_NULL")
    named = ("SCALAR", ty.name) if ty.kind == "leaf" else (ty.kind.upper(), ty.index)
    return tuple(wrappers), named


def _type_of_arg(arg: Arg) -> _TypeNode:
    """The type of an argument: its GraphQL type text (``Int``, ``[String!]``) read back, non-null on the
    outside unless the argument is optional.  Text that is not a type is reported as a scalar of that name."""
    text = arg.type_name.strip()
    required = not arg.optional
    lists = len(text) - len(text.lstrip("["))
    rest = text[lists:]
    length = 0
    while length < len(rest) and rest[length] in _NAME_CHARS:
        length += 1
    name, tail = rest[:length], rest[length:]

    def parsed() -> Optional[Tuple[str, ...]]:
        if not name or lists > 16:
            return None
        at = 0
        named_non_null = tail.startswith("!")
        at += named_non_null
        lists_non_null = []     # whether each list is non-null, innermost first, as the text closes them
        for _ in range(lists):
            if tail[at:at + 1] != "]":
                return None
            at += 1
            non_null = tail[at:at + 1] == "!"
            at += non_null
            lists_non_null.append(non_null)
        if at != len(tail):
            return None
        wrappers = []
        for depth, non_null in enumerate(reversed(lists_non_null)):
            if non_null or (depth == 0 and required):
                wrappers.append("NON_NULL")
            wrappers.append("LIST")
        if named_non_null or (lists == 0 and required):
            wrappers.append("NON_NULL")
        return tuple(wrappers)

    wrappers = parsed()
    if wrappers is None:
        return (("NON_NULL",) if required else ()), ("SCALAR", text)
    return wrappers, ("SCALAR", name)


def _custom_scalars(schema: PqlSchema) -> List[str]:
    """The scalars of a schema that GraphQL does not define: the distinct leaf names of its fields and
    arguments, in the order they first appear."""
    names: List[str] = []
    taken = set(_BUILT_IN_SCALARS) | {o.name for o in schema.objects} | {u.name for u in schema.unions} | {""}
    for obj in schema.objects:
        for field in obj.slots:
            if field is None:
                continue
            ty = field.ty
            while ty.kind in ("option", "list"):
                assert ty.inner is not None
                ty = ty.inner
            found = ([ty.name] if ty.kind == "leaf" else []) + [
                arg.type_name.strip("[]!" + "".join(c for c in arg.type_name if c.isspace())) for arg in field.args]
            for name in found:
                if name not in taken:
                    taken.add(name)
                    names.append(name)      # type: ignore[arg-type]
    return names


def _scalars(schema: PqlSchema) -> List[str]:
    """Every scalar of the schema: GraphQL's own, then the service's."""
    return list(_BUILT_IN_SCALARS) + _custom_scalars(schema)


def _bare(named: Tuple[str, Any]) -> _TypeNode:
    return (), named


def _input_value(name: str, ty: _TypeNode) -> Dict[str, Any]:
    # No argument has a default in the model: an optional argument that is left out is absent.
    return {"name": name, "description": None, "type": ty, "defaultValue": None, "isDeprecated": False,
            "deprecationReason": None}


def _directive(name: str, description: str) -> Dict[str, Any]:
    # `@skip` and `@include` each take `if: Boolean!`.
    return {"name": name, "description": description, "locations": ["FIELD", "FRAGMENT_SPREAD", "INLINE_FRAGMENT"],
            "isRepeatable": False, "args": [_input_value("if", (("NON_NULL",), ("SCALAR", "Boolean")))]}


def _type_field(schema: PqlSchema, node: _TypeNode, name: str) -> Any:
    wrappers, (kind, which) = node
    bare = not wrappers
    if name == "kind":
        return wrappers[0] if wrappers else kind
    if name == "name":
        if not bare:
            return None
        if kind == "SCALAR":
            return which
        of = schema.objects if kind == "OBJECT" else schema.unions
        return of[which].name if which < len(of) else _INVALID_TYPE
    if name == "fields":
        # The fields of an object, in slot order; hidden slots are not fields.  Nothing is deprecated.
        if bare and kind == "OBJECT" and which < len(schema.objects):
            return [f for f in schema.objects[which].slots if f is not None]
        return None
    if name == "interfaces":        # an object implements no interfaces (the model has none): an empty list
        return [] if bare and kind == "OBJECT" else None
    if name == "possibleTypes":
        if bare and kind == "UNION" and which < len(schema.unions):
            return [_bare(("OBJECT", member)) for member in schema.unions[which].members]
        return None
    if name == "ofType":            # what a NON_NULL or a LIST wraps: this reference without its outermost wrapper
        return (wrappers[1:], (kind, which)) if wrappers else None
    return None                     # description, specifiedByURL, enumValues, inputFields


def _introspection_field(schema: PqlSchema, obj: int, node: Any, name: str, args: Mapping[str, Any]) -> Any:
    """The value of field ``name`` of an introspection object: a scalar, ``None``, a node, or a list of them."""
    if obj == _Q:
        if name == "schema_":
            return schema
        if name == "typename_":     # `__typename` at the root: the name of the service's query type
            return schema.objects[schema.query].name
        wanted = args.get("name")   # type_: the type named `name`, if the schema has one
        for index, o in enumerate(schema.objects):
            if o.name == wanted:
                return _bare(("OBJECT", index))
        for index, u in enumerate(schema.unions):
            if u.name == wanted:
                return _bare(("UNION", index))
        return _bare(("SCALAR", wanted)) if wanted in _scalars(schema) else None
    if obj == _SCHEMA:
        if name == "types":         # the object types and the unions in schema order, then the scalars
            return ([_bare(("OBJECT", index)) for index in range(len(schema.objects))]
                    + [_bare(("UNION", index)) for index in range(len(schema.unions))]
                    + [_bare(("SCALAR", scalar)) for scalar in _scalars(schema)])
        if name == "queryType":
            return _bare(("OBJECT", schema.query))
        if name == "mutationType":
            return None if schema.mutation is None else _bare(("OBJECT", schema.mutation))
        if name == "directives":    # the directives the compiler knows
            return [_directive("skip", "Leaves out the field or fragment when `if` is true."),
                    _directive("include", "Keeps the field or fragment only when `if` is true.")]
        return None                 # description, subscriptionType
    if obj == _TYPE:
        return _type_field(schema, node, name)
    if obj == _FIELD:
        if name == "name":
            return node.name
        if name == "args":
            return [_input_value(arg.name, _type_of_arg(arg)) for arg in node.args]
        if name == "type":
            return _type_of_field(node.ty)
        return False if name == "isDeprecated" else None
    return node[name]               # __InputValue, __Directive: plain records (there is never an __EnumValue)


class _Introspection:
    """The evaluator: the compiled units of an introspection query, walked over the nodes."""

    def __init__(self, schema: PqlSchema, query: PqlQuery) -> None:
        self.schema = schema
        self.meta, self.string = _meta_schema()
        pql_bytes = query.pql
        count = pql_bytes[4] | pql_bytes[5] << 8
        self.units = [pql_bytes[at] | pql_bytes[at + 1] << 8 for at in range(8, 8 + 2 * count, 2)]
        self.heap = pql_bytes[8 + 2 * count:]
        self.keys = dict(zip(query.units, query.keys))
        self.out: List[str] = []

    def text(self, value: str) -> str:
        return str(self.string.to_json(value, "ijson"))

    def argument(self, arg: Arg, unit: int, at: int) -> Any:
        src = (unit >> 8) & 3
        if src == 0:
            return unit & 0xFF
        if src == 2:
            return None
        codec = self.meta.ir.type(arg.ty)
        offset = self.units[at]
        size = codec.fixed_size
        if size is None:
            size = int.from_bytes(self.heap[offset:offset + 2], "little")
            offset += 2
        return codec.from_pssz(self.heap[offset:offset + size])

    def set(self, obj_index: int, node: Any, begin: int, end: int) -> None:
        out, units = self.out, self.units
        obj = self.meta.objects[obj_index]
        out.append("{")
        at = begin
        while at < end:
            unit = units[at]
            if at > begin:
                out.append(",")
            out.append(self.text(self.keys[at]))
            out.append(":")
            at += 1
            slot = unit & 0x0FFF
            if slot == TYPENAME:
                out.append(self.text(obj.name))
                continue
            field = obj.slots[slot]
            assert field is not None
            length = 0
            if unit & SET:
                length = units[at]
                at += 1
            args: Dict[str, Any] = {}
            if unit & ARGS:
                while True:
                    arg_unit = units[at]
                    arg = field.args[(arg_unit >> 10) & 31]
                    args[arg.name] = self.argument(arg, arg_unit, at + 1)
                    at += 2 if (arg_unit >> 8) & 3 == 1 else 1
                    if arg_unit & 0x8000:
                        break
            value = _introspection_field(self.schema, obj_index, node, field.name, args)
            self.value(field.ty, value, at, at + length)
            at += length
        out.append("}")

    def value(self, ty: FieldType, value: Any, begin: int, end: int) -> None:
        out = self.out
        if value is None:
            out.append("null")
        elif isinstance(value, list):
            out.append("[")
            for i, item in enumerate(value):
                if i > 0:
                    out.append(",")
                self.value(ty, item, begin, end)
            out.append("]")
        elif ty.kind == "object":
            assert ty.index is not None
            self.set(ty.index, value, begin, end)
        elif value is True or value is False:
            out.append("true" if value else "false")
        else:
            out.append(self.text(value))


def _only_introspection(doc: Document, selections: Sequence[Selection], spreading: List[str],
                        found: List[bool]) -> bool:
    """Whether every root field under ``selections`` is an introspection field (``found``: there is one)."""
    for selection in selections:
        if isinstance(selection, AstField):
            found[0] = True
            if selection.name not in _ROOT_FIELDS:
                return False
        elif isinstance(selection, InlineFragment):
            if not _only_introspection(doc, selection.selection, spreading, found):
                return False
        else:
            fragment = next((f for f in doc.fragments if f.name == selection.name), None)
            if fragment is None or len(spreading) >= _MAX_SPREADS or selection.name in spreading:
                return False
            spreading.append(selection.name)
            only = _only_introspection(doc, fragment.selection, spreading, found)
            spreading.pop()
            if not only:
                return False
    return True


def _document_is_introspection(doc: Document) -> bool:
    if len(doc.operations) != 1 or doc.operations[0].kind != "query":
        return False
    found = [False]
    return _only_introspection(doc, doc.operations[0].selection, [], found) and found[0]


def _rewrite_root(selections: Sequence[Selection], query_type: str) -> None:
    """Renames the root introspection fields to the fields of the stand-in root, keeping each response key."""
    for selection in selections:
        if isinstance(selection, AstField):
            stand_in = _ROOT_FIELDS.get(selection.name)
            if stand_in is not None:
                if selection.alias is None:
                    selection.alias = selection.name
                selection.name = stand_in
        elif isinstance(selection, InlineFragment):
            if selection.type_condition == query_type:
                selection.type_condition = _ROOT_TYPE
            _rewrite_root(selection.selection, query_type)
        # A fragment spread: the fragment it names is rewritten where it is defined.


def is_introspection(text: Any) -> bool:
    """Whether ``text`` is an introspection query: a document with one operation, a query, whose root fields
    (through fragments) are all ``__schema``, ``__type`` or ``__typename``.  Such a query is answered by
    :func:`introspect`, not sent to the service.

    ``False`` for text that does not parse, for a document with several operations, and for a query that
    mixes introspection with the service's own fields (the compiler refuses that one, saying why).
    """
    try:
        return _document_is_introspection(parse_graphql(text))
    except GraphqlParseError:
        return False


def introspect(schema: PqlSchema, text: Any, *, variables: Any = None) -> str:
    """The GraphQL response to the introspection query ``text``, answered from ``schema``:
    ``{"data":{...}}``, or ``{"errors":[...]}`` when the text is not a valid introspection query."""
    try:
        doc = parse_graphql(text)       # a fresh document: it is rewritten below
    except GraphqlParseError as e:
        return request_error(str(e))
    if not _document_is_introspection(doc):
        return request_error(_NOT_INTROSPECTION)
    query_type = schema.objects[schema.query].name
    for operation in doc.operations:
        _rewrite_root(operation.selection, query_type)
    for fragment in doc.fragments:      # a fragment on the service's query type can only be spread at the root
        if fragment.type_condition == query_type:
            fragment.type_condition = _ROOT_TYPE
            _rewrite_root(fragment.selection, query_type)
    try:
        meta = _meta_schema()[0]
        query = compile_query(meta, doc, variables=variables)
    except PqlCompileError as e:
        # The stand-in root's field names are an implementation detail: an error names the fields as written.
        return request_error(str(e).replace('"schema_"', '"__schema"').replace('"type_"', '"__type"')
                             .replace('"typename_"', '"__typename"'))
    try:
        run = _Introspection(schema, query)
        run.out.append('{"data":')
        run.set(_Q, None, 0, len(run.units))
        run.out.append("}")
        return "".join(run.out)
    except (PsioError, RecursionError) as e:
        return request_error(str(e))


# ── A schema and a compiled query, back as text (text.rs) ────────────────────

#: The deepest nesting of selection sets and type conditions :func:`to_graphql` follows.
_MAX_NESTING = 72


def _is_name(text: str) -> bool:
    """``[_A-Za-z][_0-9A-Za-z]*``"""
    return bool(text) and text[0] not in "0123456789" and all(c in _NAME_CHARS for c in text)


def _object_name(schema: PqlSchema, index: int) -> str:
    return schema.objects[index].name if index < len(schema.objects) else _INVALID_TYPE


def _sdl_type(schema: PqlSchema, ty: FieldType, out: List[str]) -> None:
    """A field's type as GraphQL writes it: non-null unless it is an option, and the same for a list's elements."""
    closers: List[str] = []     # of the lists that are open, outermost first
    nullable = False
    while ty.kind in ("option", "list"):
        if ty.kind == "option":
            nullable = True
        else:
            out.append("[")
            closers.append("]" if nullable else "]!")
            nullable = False
        assert ty.inner is not None
        ty = ty.inner
    if ty.kind == "leaf":
        out.append(str(ty.name))
    elif ty.kind == "object":
        out.append(_object_name(schema, ty.index))      # type: ignore[arg-type]
    else:
        index = ty.index
        out.append(schema.unions[index].name if index < len(schema.unions) else _INVALID_TYPE)  # type: ignore
    if not nullable:
        out.append("!")
    out.extend(reversed(closers))


def to_sdl(schema: PqlSchema) -> str:
    """The schema in GraphQL's schema definition language (Rust ``to_sdl``).

    In order: a ``schema { .. }`` block when the roots are not the types named
    ``Query`` and ``Mutation``; a ``scalar`` for each leaf name GraphQL does
    not define, in order of first use; each object type in schema order with
    its fields in slot order (hidden slots are left out); each union.
    """
    out: List[str] = []
    query = _object_name(schema, schema.query)
    mutation = None if schema.mutation is None else _object_name(schema, schema.mutation)
    # Without a `schema` block the roots are found by name, so one is needed when a root has another name,
    # and when a type that is not the mutation root is named `Mutation`.
    by_name = query == "Query" and (mutation == "Mutation" if mutation is not None
                                    else not any(o.name == "Mutation" for o in schema.objects))
    if not by_name:
        out += ["schema {\n  query: ", query]
        if mutation is not None:
            out += ["\n  mutation: ", mutation]
        out.append("\n}\n\n")
    for scalar in _custom_scalars(schema):
        out += ["scalar ", scalar, "\n\n"]
    for obj in schema.objects:
        out += ["type ", obj.name]
        fields = [f for f in obj.slots if f is not None]
        if not fields:
            out.append("\n\n")       # `type X {}` is not SDL; a type with no fields is written bare
            continue
        out.append(" {\n")
        for field in fields:
            out += ["  ", field.name]
            if field.args:
                out.append("(")
                for i, arg in enumerate(field.args):
                    if i > 0:
                        out.append(", ")
                    out += [arg.name, ": ", arg.type_name]
                    if not arg.optional:
                        out.append("!")
                out.append(")")
            out.append(": ")
            _sdl_type(schema, field.ty, out)
            out.append("\n")
        out.append("}\n\n")
    for union in schema.unions:
        out += ["union ", union.name]
        for i, member in enumerate(union.members):
            out += [" = " if i == 0 else " | ", _object_name(schema, member)]
        out.append("\n\n")
    text = "".join(out)
    while text.endswith("\n\n"):       # one newline at the end, not two
        text = text[:-1]
    return text


def _written_type(types: Mapping[str, Any], ty: Any) -> Optional[Tuple[str, Any]]:
    """The node a value of ``ty`` is written as: through aliases, optionals and boxes, none of which the text
    shows (Rust ``written_type``)."""
    for _ in range(64):
        node = _ir_node(types, ty)
        if node is None:
            return None
        kind, body = node
        if kind == "Option" or (kind == "Custom" and body["id"] == "box"):
            ty = body["type"]
        else:
            return node
    return None


def _is_integer(text: str) -> bool:
    digits = text[1:] if text.startswith("-") else text
    return digits != "" and digits.isascii() and digits.isdigit()


def _graphql_value(types: Mapping[str, Any], ty: Any, json: str, out: List[str]) -> None:
    """The JSON text ``json``, a value of the type ``ty``, as a GraphQL literal: an object's member names are
    written bare, and so is the name of an enum's value (``RED``, not ``"RED"``: an enum literal is what
    GraphQL takes for an enum), and an integer that I-JSON writes as a string (one past 2^53) is an integer
    again.  Everything else is as JSON has it."""
    malformed = "an argument value that is not JSON"
    # Where the value is: ("object", members or None), ("list", element type or None), ("tuple", types, [next]).
    inside: List[Any] = []
    expect = _written_type(types, ty)       # the node of the value that comes next
    key_next = False

    def element() -> Optional[Tuple[str, Any]]:
        if not inside:
            return None
        frame = inside[-1]
        if frame[0] == "list":
            return _written_type(types, frame[1]) if frame[1] is not None else None
        if frame[0] == "tuple":
            index = frame[2][0]
            frame[2][0] += 1
            return _written_type(types, frame[1][index]) if index < len(frame[1]) else None
        return None

    at, n = 0, len(json)
    while at < n:
        c = json[at]
        if c == '"':
            start = at
            at += 1
            while True:
                if at >= n:
                    raise PqlError(malformed)
                if json[at] == "\\":
                    at += 2
                elif json[at] == '"':
                    break
                else:
                    at += 1
            at += 1
            text = json[start:at]
            name = text[1:-1]
            if key_next:
                if not _is_name(name):
                    raise PqlError(f"an argument has a member named {text}, which GraphQL cannot write")
                out.append(name)
                key_next = False
                expect = None
                if inside and inside[-1][0] == "object" and inside[-1][1] is not None:
                    for member in inside[-1][1]:
                        if member["name"] == name:
                            expect = _written_type(types, member["type"])
                            break
            elif expect is not None and expect[0] == "Enum" and _is_name(name) \
                    and name not in ("true", "false", "null") \
                    and any(member["name"] == name for member in expect[1]["members"]):
                out.append(name)
            elif expect is not None and expect[0] == "Int" and _is_integer(name):
                out.append(name)
            else:
                out.append(text)
        elif c in "{[":
            kind = expect[0] if expect is not None else None
            if c == "{":
                inside.append(("object", expect[1]["members"] if kind in ("Struct", "Object") else None))
            elif kind in ("List", "BoundedList", "Array"):
                inside.append(("list", expect[1]["type"]))      # type: ignore[index]
            elif kind == "Tuple":
                inside.append(("tuple", expect[1]["members"], [0]))     # type: ignore[index]
            else:
                inside.append(("list", None))
            key_next = c == "{"
            expect = element()
            out.append(c)
            at += 1
        elif c in "}]":
            if inside:
                inside.pop()
            key_next = False
            expect = None
            out.append(c)
            at += 1
        elif c == ",":
            key_next = bool(inside) and inside[-1][0] == "object"
            expect = element()
            out.append(", ")
            at += 1
        elif c == ":":
            out.append(": ")
            at += 1
        else:       # a number or a word: up to the next structural character
            start = at
            while at < n and json[at] not in '"{}[],:':
                at += 1
            out.append(json[start:at].strip())


class _TextWriter:
    def __init__(self, schema: PqlSchema, units: bytes, heap: bytes, keys: Sequence[str],
                 handlers: Optional[Mapping[str, Any]], parameters: bytes = b"",
                 names: Sequence[Any] = ()) -> None:
        self.schema = schema
        self.wire = schema.wire_schema(handlers)
        self.types = _schema_types(schema)
        self.units = units
        self.count = len(units) // 2
        self.limits = ReadLimits()
        self.heap = heap
        self.keys = keys
        self.key = 0
        self.out: List[str] = []
        #: The parameter table, and per parameter the argument that first uses it: its type is the parameter's.
        self.parameters = parameters
        self.used: List[Optional[Arg]] = [None] * (len(parameters) // 4)
        self.names = names

    def next(self, at: int, end: int) -> int:
        """The unit at ``at``, which must be inside the set that ends at ``end``."""
        if at >= end or at >= self.count:
            raise PqlError(_MALFORMED_PQL)
        return self.units[2 * at] | self.units[2 * at + 1] << 8

    def alias(self, name: str) -> None:
        """Writes the next response key as an alias, unless it is ``name``."""
        if self.key >= len(self.keys):
            raise PqlError("fewer keys than fields")
        key = self.keys[self.key]
        self.key += 1
        if key != name:
            if not isinstance(key, str) or not _is_name(key):
                raise PqlError(f"the response key {key!r} is not a GraphQL name")
            self.out += [key, ": "]

    def set(self, obj_index: int, begin: int, end: int, depth: int) -> None:
        """The selection set ``[begin, end)`` on an object type, as ``{ ... }``."""
        if depth > _MAX_NESTING:
            raise PqlError("selection sets nested too deeply")
        if begin >= end:
            raise PqlError("an empty selection set")
        if obj_index >= len(self.schema.objects):
            raise PqlError(_MALFORMED_PQL)
        obj = self.schema.objects[obj_index]
        out = self.out
        out.append("{\n")
        at = begin
        while at < end:
            unit = self.next(at, end)
            at += 1
            if unit & 0xC000:
                raise PqlError(_MALFORMED_PQL)
            out.append("  " * (depth + 1))
            slot = unit & 0x0FFF
            if slot == TYPENAME:
                if unit & (SET | ARGS):
                    raise PqlError(_MALFORMED_PQL)
                self.alias("__typename")
                out.append("__typename\n")
                continue
            field = obj.slots[slot] if slot < len(obj.slots) else None
            if field is None:
                raise PqlError("no such field")
            self.alias(field.name)
            out.append(field.name)
            child = _composite_of(field.ty)
            if (child is not None) != bool(unit & SET):
                raise PqlError("a selection set exactly where a field is an object")
            length = 0
            if unit & SET:
                length = self.next(at, end)
                at += 1
            if unit & ARGS:
                at = self.arguments(field, at, end)
            elif any(not arg.optional for arg in field.args):
                raise PqlError("a required argument is missing")
            if length > end - at:
                raise PqlError("a selection set longer than its parent")
            if child is not None:
                out.append(" ")
                if child[0] == "object":
                    self.set(child[1], at, at + length, depth + 1)
                else:
                    self.union(child[1], at, at + length, depth + 1)
            at += length
            out.append("\n")
        out += ["  " * depth, "}"]

    def union(self, union_index: int, begin: int, end: int, depth: int) -> None:
        """The selection ``[begin, end)`` on a union: one ``... on Member { ... }`` per block."""
        if depth > _MAX_NESTING:
            raise PqlError("selection sets nested too deeply")
        if begin >= end:
            raise PqlError("an empty selection set")
        schema = self.schema
        if union_index >= len(schema.unions):
            raise PqlError(_MALFORMED_PQL)
        union = schema.unions[union_index]
        out = self.out
        out.append("{\n")
        last = -1
        at = begin
        while at < end:
            unit = self.next(at, end)
            at += 1
            index = unit & 0x0FFF
            if unit & 0xF000 != ON or index <= last:
                raise PqlError("a union needs one type condition per member, in order")
            last = index
            if index >= len(union.members):
                raise PqlError("no such member of the union")
            member = union.members[index]
            length = self.next(at, end)
            at += 1
            if length > end - at:
                raise PqlError("a selection set longer than its parent")
            if member >= len(schema.objects):
                raise PqlError(_MALFORMED_PQL)
            out += ["  " * (depth + 1), "... on ", schema.objects[member].name, " "]
            self.set(member, at, at + length, depth + 1)
            out.append("\n")
            at += length
        out += ["  " * depth, "}"]

    def arguments(self, field: Field, at: int, end: int) -> int:
        """The argument units at ``at``, as ``(name: value, ...)``; returns the unit after them."""
        out = self.out
        given = 0
        out.append("(")
        while True:
            unit = self.next(at, end)
            at += 1
            index = (unit >> 10) & 31
            if index >= len(field.args):
                raise PqlError("no such argument")
            arg = field.args[index]
            if given & (1 << index):
                raise PqlError("an argument given twice")
            if given:
                out.append(", ")
            given |= 1 << index
            out += [arg.name, ": "]
            src = (unit >> 8) & 3
            if src == 0:
                # The compiler puts a value in the unit only for an integer type; for any other the text
                # would not compile.
                bits = _wire_int_bits(self.types, arg.ty)
                if bits is None or not 8 <= bits <= 64:
                    raise PqlError("an immediate for an argument that is not an integer")
                out.append(str(unit & 0xFF))
            elif src == 1:
                offset = self.next(at, end)
                at += 1
                self.heap_value(arg.ty, offset)
            elif src == 2:
                if not arg.optional:
                    raise PqlError("null for an argument that is not optional")
                out.append("null")
            else:
                number = unit & 0xFF
                if number >= len(self.used):
                    raise PqlError("no such parameter")
                first = self.used[number]
                if first is None:
                    self.used[number] = arg
                elif first.ty != arg.ty or first.type_name != arg.type_name:
                    raise PqlError("a parameter given to arguments of different types")
                out.append("$")
                self.parameter_name(number)
            if unit & 0x8000:
                break
        if any(not arg.optional and not given & (1 << index) for index, arg in enumerate(field.args)):
            raise PqlError("a required argument is missing")
        out.append(")")
        return at

    def parameter_name(self, number: int) -> None:
        """The name of parameter ``number``: the one the query was prepared with, or ``p<number>`` when the
        names are not known."""
        if number < len(self.names):
            name = getattr(self.names[number], "name", None)
            if not isinstance(name, str) or not _is_name(name):
                raise PqlError(f"the parameter name {name!r} is not a GraphQL name")
            self.out.append(name)
        else:
            self.out.append(f"p{number}")

    def definitions(self) -> str:
        """The definitions of the parameters, as ``($a: Int!, $b: String = "x") ``.  The body is written
        already: what uses a parameter says its type."""
        body, self.out = self.out, ["("]
        out = self.out
        table = self.parameters
        for number, arg in enumerate(self.used):
            if arg is None:
                raise PqlError("a parameter that no argument uses")
            flags = table[4 * number] | table[4 * number + 1] << 8
            default = table[4 * number + 2] | table[4 * number + 3] << 8
            if flags & ~(PARAM_REQUIRED | PARAM_DEFAULT):
                raise PqlError(_MALFORMED_PQL)
            if number > 0:
                out.append(", ")
            out.append("$")
            self.parameter_name(number)
            out += [": ", arg.type_name]
            if flags & PARAM_REQUIRED:
                out.append("!")
            elif not arg.optional and not flags & PARAM_DEFAULT:
                raise PqlError("a parameter that may be null for an argument that is required")
            if flags & PARAM_DEFAULT:
                out.append(" = ")
                self.heap_value(arg.ty, default)
            elif default:
                raise PqlError(_MALFORMED_PQL)
        out.append(") ")
        self.out = body
        return "".join(out)

    def heap_value(self, ty: Any, offset: int) -> None:
        """The value at ``offset`` in the heap — the PSSZ of ``ty``, after a u16 byte count unless the type
        has a fixed size — as a GraphQL literal."""
        outside = "an argument value outside the heap"
        heap = self.heap
        try:
            codec = self.wire.type(ty)
            size = codec.fixed_size
        except PsioError as e:
            raise PqlError(str(e)) from e
        if size is None:
            if offset + 2 > len(heap):
                raise PqlError(outside)
            size = heap[offset] | heap[offset + 1] << 8
            offset += 2
        if offset + size > len(heap):
            raise PqlError(outside)
        value = heap[offset:offset + size]
        try:
            # Fields the schema does not know cannot be written as text: they are refused.
            # (One budget for the argument values of the query.)
            json = codec.pssz_to_json(value, "ijson", reject_unknown=True, limits=self.limits)
        except PsioError as e:
            try:
                codec.pssz_to_json(value, "ijson", limits=self.limits)
            except PsioError:
                raise PqlError(f"an argument value that is not valid: {e}") from e
            raise PqlError("an argument value with fields its type does not have") from None
        _graphql_value(self.types, ty, json, self.out)


def to_graphql(schema: PqlSchema, query: Any, *, handlers: Optional[Mapping[str, Any]] = None) -> str:
    """The GraphQL text of a compiled query (Rust ``to_graphql``).

    Compiling the result against the same ``schema`` (and ``handlers``, and no
    variables) gives the same ``pql``, byte for byte, and the same ``keys``,
    for any ``query`` the compiler produced.  A response key is written as an
    alias only where it differs from the field's name; a mutation starts with
    ``mutation``; what is selected on a union is written as
    ``... on Member { ... }`` for each member; an argument value in the heap
    is decoded with the schema and written as a literal.  Fragments,
    directives and the variables that were given a value when the query was
    compiled are not recovered: the compiler resolved them.

    The parameters of a prepared query (:func:`prepare`) are written as its
    variables again — ``query($id: Int!, $first: Int = 25) {`` — each with the
    type of the argument it is given to and its default, and preparing that
    text gives the same ``pql``.  Their names are those of
    ``query.parameters``; ``$p0``, ``$p1``, ... when ``query`` has none.

    ``query`` is a :class:`PqlQuery`, or anything with ``pql`` and ``keys``:
    they need not come from the compiler, and anything that is not a
    well-formed query against ``schema`` is a :class:`PqlError`.
    """
    try:
        pql_bytes = bytes(query.pql)
        keys = list(query.keys)
    except (AttributeError, TypeError, ValueError):
        raise PqlError("not a pql query") from None
    try:
        names = tuple(getattr(query, "parameters", ()))
    except TypeError:
        raise PqlError("not a pql query") from None
    if len(pql_bytes) < 8 or pql_bytes[0] != 0x70 or pql_bytes[1] != 1:
        raise PqlError("not a pql query")
    parameter_count = pql_bytes[3]
    unit_count = pql_bytes[4] | pql_bytes[5] << 8
    heap_bytes = pql_bytes[6] | pql_bytes[7] << 8
    units_end = 8 + 2 * unit_count
    heap_at = units_end + 4 * parameter_count
    if len(pql_bytes) != heap_at + heap_bytes:
        raise PqlError("the size does not match the header")
    if pql_bytes[2] == 0:
        root, prefix = schema.query, "query" if parameter_count else ""
    elif pql_bytes[2] == 1:
        if schema.mutation is None:
            raise PqlError("a mutation for a schema that has none")
        root, prefix = schema.mutation, "mutation" if parameter_count else "mutation "
    else:
        raise PqlError("not a pql query")
    if names and len(names) != parameter_count:
        raise PqlError("the parameter names are not one per parameter")
    writer = _TextWriter(schema, pql_bytes[8:units_end], pql_bytes[heap_at:], keys, handlers,
                         pql_bytes[units_end:heap_at], names)
    try:
        writer.set(root, 0, unit_count, 0)
    except RecursionError:
        raise PqlError("selection sets nested too deeply") from None
    if writer.key != len(keys):
        raise PqlError("more keys than fields")
    definitions = writer.definitions() if parameter_count else ""
    return prefix + definitions + "".join(writer.out)
