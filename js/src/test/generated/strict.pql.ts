// Generated from a prepared pql query (pql-prepare). Do not edit.

import { pqlQuery, type PqlTypedQuery } from "../../pql-runtime.js";

/** The variables of the query: what `request` takes. */
export interface StrictVariables {
  /** `$fail: Boolean!` */
  fail: boolean;
}

/** The data of the answer: what `read` gives as `data`. */
export interface StrictData {
  /**
   * A field that can fail, and is null when it does: every other field
   * of the query is still answered.
   */
  fragile: number | null;
  /**
   * A number that cannot be null and, when asked, is not a number: the
   * field fails with nothing nullable above it.
   */
  strict: number;
}

/** The prepared query as `pqlQuery` takes it (for a page that reads scalars of its own: `pqlQuery(strictArtifact, { scalars })`). */
export const strictArtifact =
  "cHFsYQEXAAAAcAEAAQUAAQAFIACBAAAHIACDAQAAAAC3zn5mCT1qBtsAAAB7ImsiOlsiZnJhZ2lsZSIsInN0cmljdCJdLCJ1IjpbMCwzXSwicCI6WzIsMywzLDNdLCJ2IjpbWyJmYWlsIiwxLDQsMV1dLCJuIjpbeyJrIjoiciIsInciOjEsIm0iOltbImZyYWdpbGUiLDEsLTEsMV0sWyJzdHJpY3QiLDMsOCwwXV0sImgiOjF9LHsiayI6Im8iLCJ0IjoyfSx7ImsiOiJpIiwicyI6NH0seyJrIjoiZiIsInMiOjh9LHsiayI6ImIifV0sImQiOjAsImgiOjgxMDk4MTE1MX0=";

/**
 * The query, prepared:
 *
 *     query($fail: Boolean!) {
 *       fragile(fail: false)
 *       strict(fail: $fail)
 *     }
 */
export const strictQuery: PqlTypedQuery<StrictVariables, StrictData> = /* @__PURE__ */ pqlQuery(strictArtifact);
