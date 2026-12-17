// Generated from a prepared pql query (pql-prepare). Do not edit.

import { pqlQuery, type PqlTypedQuery } from "../../pql-runtime.js";

/** The variables of the query: what `request` takes. */
export interface ScalarsVariables {
  /**
   * 0 the largest of each, 1 the smallest, anything else
   * zero and empty.
   *
   * `$which: Int!`
   */
  which: number;
}

/** The data of the answer: what `read` gives as `data`. */
export interface ScalarsData {
  /** One value of every scalar. */
  scalars: {
    u8Value: number;
    u16Value: number;
    u32Value: number;
    /** 64 bits: a number cannot hold every value of it. */
    u64Value: bigint;
    i8Value: number;
    i16Value: number;
    i32Value: number;
    i64Value: bigint;
    f32Value: number;
    f64Value: number;
    flag: boolean;
    text: string;
    /** Bytes that need not be text. */
    raw: Uint8Array;
    wide: bigint;
    /** Bytes, as a list of them. */
    bytes: Uint8Array;
    color: "RED" | "GREEN" | "BLUE" | number;
    account: bigint;
  };
}

/** The prepared query as `pqlQuery` takes it (for a page that reads scalars of its own: `pqlQuery(scalarsArtifact, { scalars })`). */
export const scalarsArtifact =
  "cHFsYQE0AAAAcAEAARQAAAAAMBEAAIMAAAEAAgADAAQABQAGAAcACAAJAAoACwAMAA0ADgAPABAAAQAAAMihimL9ifbNNgQAAHsiayI6WyJzY2FsYXJzIiwidThWYWx1ZSIsInUxNlZhbHVlIiwidTMyVmFsdWUiLCJ1NjRWYWx1ZSIsImk4VmFsdWUiLCJpMTZWYWx1ZSIsImkzMlZhbHVlIiwiaTY0VmFsdWUiLCJmMzJWYWx1ZSIsImY2NFZhbHVlIiwiZmxhZyIsInRleHQiLCJyYXciLCJ3aWRlIiwiYnl0ZXMiLCJjb2xvciIsImFjY291bnQiXSwidSI6WzAsMyw0LDUsNiw3LDgsOSwxMCwxMSwxMiwxMywxNCwxNSwxNiwxNywxOCwxOV0sInAiOlsyLDMsMyw1LDMsMTMsMywyMiwzLDMxLDMsNDAsMyw0OCwzLDU3LDMsNjYsNCw1LDQsMTQsNCwyMyw0LDI4LDQsMzMsNCwzNyw0LDQyLDQsNDgsNCw1NF0sInYiOltbIndoaWNoIiwxLDIsMV1dLCJuIjpbeyJrIjoiciIsInciOjQsIm0iOltbInNjYWxhcnMiLDEsLTEsMF1dLCJoIjoxfSx7ImsiOiJyIiwidyI6NCwibSI6W1sidThWYWx1ZSIsMiwxLDBdLFsidTE2VmFsdWUiLDMsMiwwXSxbInUzMlZhbHVlIiw0LDQsMF0sWyJ1NjRWYWx1ZSIsNSw4LDBdLFsiaThWYWx1ZSIsNiwxLDBdLFsiaTE2VmFsdWUiLDcsMiwwXSxbImkzMlZhbHVlIiw4LDQsMF0sWyJpNjRWYWx1ZSIsOSw4LDBdLFsiZjMyVmFsdWUiLDEwLDQsMF0sWyJmNjRWYWx1ZSIsMTEsOCwwXSxbImZsYWciLDEyLDEsMF0sWyJ0ZXh0IiwxMywtMSwwXSxbInJhdyIsMTQsLTEsMF0sWyJ3aWRlIiwxNSwzMiwwXSxbImJ5dGVzIiwxNCwtMSwwXSxbImNvbG9yIiwxNiwxLDBdLFsiYWNjb3VudCIsMTcsOCwwXV0sImgiOjF9LHsiayI6ImkiLCJzIjoxfSx7ImsiOiJpIiwicyI6Mn0seyJrIjoiaSIsInMiOjR9LHsiayI6ImkiLCJzIjo4fSx7ImsiOiJpIiwicyI6MSwiZyI6MX0seyJrIjoiaSIsInMiOjIsImciOjF9LHsiayI6ImkiLCJzIjo0LCJnIjoxfSx7ImsiOiJpIiwicyI6OCwiZyI6MX0seyJrIjoiZiIsInMiOjR9LHsiayI6ImYiLCJzIjo4fSx7ImsiOiJiIn0seyJrIjoicyJ9LHsiayI6InkifSx7ImsiOiJpIiwicyI6MzJ9LHsiayI6ImkiLCJzIjoxLCJlIjpbWzAsIlJFRCJdLFsxLCJHUkVFTiJdLFs3LCJCTFVFIl1dfSx7ImsiOiJjIiwiaSI6IkFjY291bnROdW1iZXIiLCJ0Ijo1fV0sImQiOjAsImgiOjgxMDk4MTE1MX0=";

/**
 * The query, prepared:
 *
 *     query($which: Int!) {
 *       scalars(which: $which) {
 *         u8Value u16Value u32Value u64Value i8Value i16Value i32Value i64Value
 *         f32Value f64Value flag text raw wide bytes color account
 *       }
 *     }
 */
export const scalarsQuery: PqlTypedQuery<ScalarsVariables, ScalarsData> = /* @__PURE__ */ pqlQuery(scalarsArtifact);
