// Generated from a prepared pql query (pql-prepare). Do not edit.

import { pqlQuery, type PqlTypedQuery } from "../../pql-runtime.js";

/** The variables of the query: what `request` takes. */
export interface FragileVariables {
  /** `$fail: Boolean!` */
  fail: boolean;
}

/** The data of the answer: what `read` gives as `data`. */
export interface FragileData {
  /**
   * A field that can fail, and is null when it does: every other field
   * of the query is still answered.
   */
  before: number | null;
  /**
   * A field that can fail, and is null when it does: every other field
   * of the query is still answered.
   */
  fragile: number | null;
  /** Rows of which some fail: each is null where it failed. */
  someFail: ({
    depth: number;
    /** Null at the end of a record: a writer leaves it out. */
    label: string | null;
  } | null)[];
}

/** The prepared query as `pqlQuery` takes it (for a page that reads scalars of its own: `pqlQuery(fragileArtifact, { scalars })`). */
export const fragileArtifact =
  "cHFsYQEfAAAAcAEAAQkAAQAFIACBAAAFIACDBhACAAAAAgABAAAAAO0HffYU5knyugEAAHsiayI6WyJiZWZvcmUiLCJmcmFnaWxlIiwic29tZUZhaWwiLCJkZXB0aCIsImxhYmVsIl0sInUiOlswLDMsNSw3LDhdLCJwIjpbMiwzLDMsMyw0LDMsNCwxNCw0LDIwXSwidiI6W1siZmFpbCIsMSwxMCwxXV0sIm4iOlt7ImsiOiJyIiwidyI6NCwibSI6W1siYmVmb3JlIiwxLC0xLDFdLFsiZnJhZ2lsZSIsMywtMSwxXSxbInNvbWVGYWlsIiw0LC0xLDBdXSwiaCI6MX0seyJrIjoibyIsInQiOjJ9LHsiayI6ImkiLCJzIjo0fSx7ImsiOiJvIiwidCI6Mn0seyJrIjoibCIsInQiOjUsInciOjQsImYiOi0xfSx7ImsiOiJvIiwidCI6Nn0seyJrIjoiciIsInciOjQsIm0iOltbImRlcHRoIiw3LDEsMF0sWyJsYWJlbCIsOCwtMSwxXV0sImgiOjF9LHsiayI6ImkiLCJzIjoxfSx7ImsiOiJvIiwidCI6OSwieiI6MX0seyJrIjoicyJ9LHsiayI6ImIifV0sImQiOjAsImgiOjgxMDk4MTE1MX0=";

/**
 * The query, prepared:
 *
 *     query($fail: Boolean!) {
 *       before: fragile(fail: false)
 *       fragile(fail: $fail)
 *       someFail { depth label }
 *     }
 */
export const fragileQuery: PqlTypedQuery<FragileVariables, FragileData> = /* @__PURE__ */ pqlQuery(fragileArtifact);
