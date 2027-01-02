// psio — PSIO serialization for JavaScript and TypeScript.
//
// PSSZ (binary), key (order-preserving binary), JSON / I-JSON (text) and
// pjson, from a Schema IR fetched at run time or from types declared in
// TypeScript. See README.md.

export {
  // Schema-driven codec: PSSZ, key, JSON / I-JSON and views from a Schema IR
  PsszSchema,
  PsszType,
  PsszError,
  PsszNaN,
  PsszNegativeZero,
  PsszJsonText,
  PsszView,
  RecordView,
  TupleView,
  ListView,
  VariantView,
  IR_VERSION,
  jsonToPssz,
  psszToJson,
  validatePssz,
  keyPrefixUpperBound,
  PsszInterface,
  PsszMethod,
  functionTypeToJson,
  type PsszSchemaValidation,
  type PsszKeyValidation,
  type PsszErrorKind,
  type PsszWidth,
  type PsszTypeOptions,
  type PsszSchemaOptions,
  type PsszCustomHandler,
  type PsszCustomHandlers,
  type PsszNestedBytes,
  type PsszDecodeOptions,
  type PsszValidatedViewOptions,
  type PsszReader,
  type PsszCursor,
  type PsszReadLimits,
  DEFAULT_ZERO_SIZE_ELEMENTS,
  READ_LIMIT_MESSAGE,
  defaultReadLimits,
  type PsszToJsonOptions,
  type PsszValidation,
  type PsszSchemaInput,
  type PsszTypeInput,
  type JsonFormat,
  type IrSchema,
  type IrAnyType,
  type IrMember,
  type IrAttribute,
  type IrTypeValue,
  type IrEnum,
  type IrEnumerator,
  type IrFunc,
  type IrFunctionType,
  type IrResource,
  type IrInterface,
  type IrWorld,
  type IrUse,
  type CompactEnumerator,
  type CompactType,
  type Some,
  type VariantValue,
  type BitsValue,
} from './pssz.js';

// PSSZ bytes straight to JSON / I-JSON text: a type prepared once, for many values.
export { PsszJsonTranscoder } from './pssz-transcode.js';

export {
  // Typed definitions: declare a type, get its Schema IR and a typed codec
  TypeDef,
  Field,
  generateSchema,
  SchemaBuilder,
  bool, char,
  u8, u16, u32, u64, u128, u256,
  i8, i16, i32, i64, i128,
  f32, f64,
  utf8, boundedUtf8, rawString, jsonValue,
  bytes, boundedBytes, fixedBytes,
  bitvector, bitlist,
  optional, list, boundedList, array, tuple, pair, map, set, nested, transparent,
  record, field, argumentTuple, variant,
  defineInterface, method, InterfaceDef, MethodDef, Method,
  enumeration, timePoint, duration, monotonic, custom, box, lazy,
  type Infer,
  type InferView,
  type CustomHandler,
  type AssocOptions,
  type FieldOptions,
  type PositionOptions,
  type ArgumentTupleOptions,
  type MethodOptions,
  type InterfaceOptions,
  type MethodOf,
  type MethodParameters,
  type ArgumentsOf,
  type ArgumentViewsOf,
  type Bounded,
  type BoundedView,
  type VariantEntries,
  type VariantOptions,
  type JsonValue,
  type RecordOptions,
  type LengthBoundOption,
  type IntText,
  type TypeDefOptions,
} from './types.js';

export {
  // Time values (docs/time.md): bigint ticks, exact Date / RFC 3339 conversions
  timePointToIso,
  timePointFromIso,
  timePointToDate,
  timePointFromDate,
  timeSchemaId,
  parseTimeSchemaId,
  reservedTimeId,
  timeFractionDigits,
  type TimeKind,
  type TimeUnit,
  type TickType,
} from './time.js';

// Schema comparison: may one type / method / interface / schema replace another, and are two
// the same (the port of C++ psio::pssz_ir::evolves_from / equivalent)
export {
  psszEvolvesFrom, psszEquivalent,
  type PsszCompatibility, type PsszCompatibilityCode, type PsszCompare, type PsszCompareOptions, type PsszComparable,
  type PsszTypeLike,
} from './pssz-evolve.js';

export { toHex, fromHex } from './hex.js';

// WIT text of a schema (the port of C++ psio::emit_wit)
export { emitWit } from './wit.js';

export {
  // Names as 64-bit numbers: identifiers (psio/name.hpp) and method names
  // (psio/compress_name.hpp)
  nameToNumber,
  numberToName,
  methodToNumber,
  numberToMethod,
  isHashName,
  isCompressedName,
} from './compress-name.js';

export { PJSON_WIRE_REVISION, pjsonEncode, pjsonEncodeChecked, pjsonDecode, pjsonValidate, pjsonCanonicalize, pjsonLazy, PjsonError, PjsonDecimal, PjsonFloat, PjsonString,
         PjsonTypedArray, PjsonRows, PjsonObject, type PjsonValue } from './pjson.js';

// Formats as values: code generic over the format (psio#18).
export { formats, type Format, type FormatType, type FormatValidation } from './format.js';

// pql: a GraphQL query as bytes. The client side: query text -> pql against a
// service's published schema, and the PSSZ answer -> the GraphQL JSON response
// (the port of the client of Rust psio::graphql).
export {
  parseGraphql,
  GraphqlParseError,
  type GraphqlPos,
  type GraphqlDocument,
  type GraphqlOperation,
  type GraphqlOperationKind,
  type GraphqlVariableDef,
  type GraphqlTypeExpr,
  type GraphqlFragment,
  type GraphqlSelection,
  type GraphqlField,
  type GraphqlFragmentSpread,
  type GraphqlInlineFragment,
  type GraphqlArgument,
  type GraphqlDirective,
  type GraphqlValue,
  parseGraphqlSchema,
  type GraphqlSchemaDocument,
  type GraphqlTypeDefinition,
  type GraphqlTypeKind,
  type GraphqlFieldDefinition,
  type GraphqlInputValueDefinition,
} from './graphql-parser.js';

export {
  loadSchema,
  compileQuery,
  compileDocument,
  prepareQuery,
  prepareDocument,
  preparedRequest,
  preparedValues,
  readAnswer,
  deriveResponseType,
  requestError,
  pqlFold,
  pqlMemberSignature,
  pqlSchemaHash,
  PQL_SIGNATURE_START,
  PQL_TYPENAME_SIGNATURE,
  PqlSchema,
  PqlError,
  PqlSchemaError,
  PqlCompileError,
  PqlAnswerError,
  PqlRequestError,
  type PqlSchemaValue,
  type PqlScalarDoc,
  type PqlObjectType,
  type PqlUnionType,
  type PqlField,
  type PqlFieldType,
  type PqlArg,
  type PqlQuery,
  type PqlVariables,
  type PqlCompileOptions,
  type PqlPrepareOptions,
  type PqlParameter,
  type PqlReadOptions,
} from './pql.js';

export {
  PqlClient, type PqlPost, type PqlTransport, type PqlClientOptions, type PqlRunOptions, type PqlOutcome,
} from './pql-client.js';

// Introspection (`__schema`, `__type`), answered from the published schema.
export { isIntrospection, introspect } from './pql-introspection.js';

// A schema as SDL, and a compiled query back as GraphQL text.
export { toSdl, toGraphql, describeSchema, undescribeSchema, PqlTextError } from './pql-text.js';

// A query prepared ahead of time. The build-time half (it compiles): a schema
// and a text to a JSON artifact, and TypeScript types for it.
export { prepareArtifact, queryArtifact, artifactTypes, type PqlArtifactTypesOptions } from './pql-artifact.js';

// The run-time half: requests from, and answers read with, an artifact. It
// imports neither the GraphQL parser nor the compiler (also `psio/pql-prepared`).
export {
  loadPrepared,
  PqlPrepared,
  PqlArtifactError,
  PQL_ARTIFACT_FORMAT,
  PQL_ARTIFACT_VERSION,
  type PqlArtifact,
  type PqlArtifactDescription,
  type PqlArtifactParameter,
  type PqlPreparedOptions,
  type PqlResponse,
} from './pql-prepared.js';

// The typed run time: a prepared query's request from typed variables, and its
// answer's packed bytes read as typed values (bigint, Uint8Array, null), with
// no JSON in between. It imports nothing (also `psio/pql-runtime`).
export {
  pqlQuery,
  pqlJson,
  PqlTypedQuery,
  PQL_TYPED_MAGIC,
  type PqlAnswer,
  type PqlFieldError,
  type PqlJsonResponse,
  type PqlPlan,
  type PqlPlanNode,
  type PqlScalar,
  type PqlTypedOptions,
} from './pql-runtime.js';

// Its build-time half: the binary artifact, the types and the module of a
// prepared query (also `psio/pql-prepare`).
export {
  prepareTyped,
  typedArtifact,
  typedModule,
  typedPlan,
  typedTypes,
  type PqlTypedModuleOptions,
  type PqlTypedPrepared,
  type PqlTypedTypesOptions,
} from './pql-typed.js';
