// Generated from a prepared pql query (pql-prepare). Do not edit.

import { pqlQuery, type PqlTypedQuery } from "../../pql-runtime.js";

/** The variables of the query: what `request` takes. */
export interface EchoVariables {
  /** `$id: UInt64!` */
  id: bigint | number;
  /** `$signed: Int64!` */
  signed: bigint | number;
  /** `$bytes: [Int!]!` */
  bytes: Uint8Array;
  /** `$maybe: UInt64` */
  maybe?: bigint | number | null;
  /** `$color: Color` */
  color?: "RED" | "GREEN" | "BLUE" | number | null;
  /** `$words: [String!]!` */
  words: string[];
  /** `$ids: [UInt64!]!` */
  ids: (bigint | number)[];
  /** `$account: AccountNumber!` */
  account: bigint | number;
  /** `$ratio: Float!` */
  ratio: number;
  /** `$small: Int!` */
  small: number;
  /** `$on: Boolean!` */
  on: boolean;
}

/** The data of the answer: what `read` gives as `data`. */
export interface EchoData {
  /** What it was given, as it was given. */
  echo: {
    id: bigint;
    signed: bigint;
    bytes: Uint8Array;
    maybe: bigint | null;
    color: ("RED" | "GREEN" | "BLUE" | number) | null;
    words: string[];
    ids: bigint[];
    account: bigint;
    ratio: number;
    small: number;
    on: boolean;
  };
}

/** The prepared query as `pqlQuery` takes it (for a page that reads scalars of its own: `pqlQuery(echoArtifact, { scalars })`). */
export const echoArtifact =
  "cHFsYQFkAAAAcAEACxgAAAABMAsAAAMBBwILAw8EEwUXBhsHHwgjCScKqwAAAQACAAMABAAFAAYABwAIAAkACgABAAAAAQAAAAEAAAAAAAAAAAAAAAEAAAABAAAAAQAAAAEAAAABAAAAAQAAALHiAgsIt3Pu8QMAAHsiayI6WyJlY2hvIiwiaWQiLCJzaWduZWQiLCJieXRlcyIsIm1heWJlIiwiY29sb3IiLCJ3b3JkcyIsImlkcyIsImFjY291bnQiLCJyYXRpbyIsInNtYWxsIiwib24iXSwidSI6WzAsMTMsMTQsMTUsMTYsMTcsMTgsMTksMjAsMjEsMjIsMjNdLCJwIjpbMiwzLDMsNSwzLDgsMywxNSwzLDIxLDMsMjcsMywzMywzLDM5LDMsNDMsMyw1MSwzLDU3LDMsNjNdLCJ2IjpbWyJpZCIsMSwyLDhdLFsic2lnbmVkIiwxLDMsOF0sWyJieXRlcyIsMSw0LC0xXSxbIm1heWJlIiwyLDIsOF0sWyJjb2xvciIsMiw3LDFdLFsid29yZHMiLDEsMTUsLTFdLFsiaWRzIiwxLDE2LC0xXSxbImFjY291bnQiLDEsMTEsOF0sWyJyYXRpbyIsMSwxMiw4XSxbInNtYWxsIiwxLDEzLDJdLFsib24iLDEsMTQsMV1dLCJuIjpbeyJrIjoiciIsInciOjQsIm0iOltbImVjaG8iLDEsLTEsMF1dLCJoIjoxfSx7ImsiOiJyIiwidyI6NCwibSI6W1siaWQiLDIsOCwwXSxbInNpZ25lZCIsMyw4LDBdLFsiYnl0ZXMiLDQsLTEsMF0sWyJtYXliZSIsNSwtMSwxXSxbImNvbG9yIiw2LC0xLDFdLFsid29yZHMiLDgsLTEsMF0sWyJpZHMiLDEwLC0xLDBdLFsiYWNjb3VudCIsMTEsOCwwXSxbInJhdGlvIiwxMiw4LDBdLFsic21hbGwiLDEzLDIsMF0sWyJvbiIsMTQsMSwwXV0sImgiOjF9LHsiayI6ImkiLCJzIjo4fSx7ImsiOiJpIiwicyI6OCwiZyI6MX0seyJrIjoieSJ9LHsiayI6Im8iLCJ0IjoyfSx7ImsiOiJvIiwidCI6N30seyJrIjoiaSIsInMiOjEsImUiOltbMCwiUkVEIl0sWzEsIkdSRUVOIl0sWzcsIkJMVUUiXV19LHsiayI6ImwiLCJ0Ijo5LCJ3Ijo0LCJmIjotMX0seyJrIjoicyJ9LHsiayI6ImwiLCJ0IjoyLCJ3Ijo0LCJmIjo4fSx7ImsiOiJjIiwiaSI6IkFjY291bnROdW1iZXIiLCJ0IjoyfSx7ImsiOiJmIiwicyI6OH0seyJrIjoiaSIsInMiOjIsImciOjF9LHsiayI6ImIifSx7ImsiOiJsIiwidCI6OSwidyI6NCwiZiI6LTF9LHsiayI6ImwiLCJ0IjoyLCJ3Ijo0LCJmIjo4fV0sImQiOjAsImgiOjgxMDk4MTE1MX0=";

/**
 * The query, prepared:
 *
 *     query($id: UInt64!, $signed: Int64!, $bytes: [Int!]!, $maybe: UInt64, $color: Color, $words: [String!]!, $ids: [UInt64!]!, $account: AccountNumber!, $ratio: Float!, $small: Int!, $on: Boolean!) {
 *       echo(id: $id, signed: $signed, bytes: $bytes, maybe: $maybe, color: $color, words: $words, ids: $ids, account: $account, ratio: $ratio, small: $small, on: $on) {
 *         id signed bytes maybe color words ids account ratio small on
 *       }
 *     }
 */
export const echoQuery: PqlTypedQuery<EchoVariables, EchoData> = /* @__PURE__ */ pqlQuery(echoArtifact);
