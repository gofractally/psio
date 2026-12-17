// Generated from a prepared pql query (pql-prepare). Do not edit.

import { pqlQuery, type PqlTypedQuery } from "../../pql-runtime.js";

/** The variables of the query: what `request` takes. */
export interface RowsVariables {
  /**
   * how many rows (2 unless said).
   *
   * `$first: Int` (has a default)
   */
  first?: number | null;
  /**
   * the cursor of the row before the first one wanted.
   *
   * `$after: UInt64`
   */
  after?: bigint | number | null;
}

/** The data of the answer: what `read` gives as `data`. */
export interface RowsData {
  /**
   * The table, by pages. The cursor of a row is its id: a number, not
   * text.
   */
  rows: {
    edges: {
      cursor: bigint;
      node: {
        /** The row's key, and its cursor: beyond 2^53. */
        id: bigint;
        name: string;
        tags: string[];
        /** The row's bytes; empty for the first. */
        payload: Uint8Array;
        /** Null for every other row. */
        note: string | null;
        inner: {
          depth: number;
          weights: number[];
          /** Null at the end of a record: a writer leaves it out. */
          label: string | null;
        };
        maybeInner: {
          /** Null at the end of a record: a writer leaves it out. */
          label: string | null;
          depth: number;
        } | null;
        amounts: bigint[];
        maybeList: number[] | null;
        listOfMaybe: (number | null)[];
        /**
         * No longer filled in.
         *
         * @deprecated use `name`
         */
        title: string | null;
      };
    }[];
    pageInfo: {
      hasPreviousPage: boolean;
      hasNextPage: boolean;
      startCursor: bigint | null;
      endCursor: bigint | null;
    };
    nodes: {
      /** The row's key, and its cursor: beyond 2^53. */
      id: bigint;
    }[];
  };
}

/** The prepared query as `pqlQuery` takes it (for a page that reads scalars of its own: `pqlQuery(rowsArtifact, { scalars })`). */
export const rowsArtifact =
  "cHFsYQFcAAAAcAEAAiQABAACMCAAAAMBhwAQFQABAAAQEgAAAAEAAgADAAQABRADAAAAAQACAAYQAgACAAAABwAIAAkACgABEAQAAAABAAIAAwACEAEAAAACAAAAAAAAAAIAAAA11rXFvd3TqfIGAAB7ImsiOlsicm93cyIsImVkZ2VzIiwiY3Vyc29yIiwibm9kZSIsImlkIiwibmFtZSIsInRhZ3MiLCJwYXlsb2FkIiwibm90ZSIsImlubmVyIiwiZGVwdGgiLCJ3ZWlnaHRzIiwibGFiZWwiLCJtYXliZUlubmVyIiwibGFiZWwiLCJkZXB0aCIsImFtb3VudHMiLCJtYXliZUxpc3QiLCJsaXN0T2ZNYXliZSIsInRpdGxlIiwicGFnZUluZm8iLCJoYXNQcmV2aW91c1BhZ2UiLCJoYXNOZXh0UGFnZSIsInN0YXJ0Q3Vyc29yIiwiZW5kQ3Vyc29yIiwibm9kZXMiLCJpZCJdLCJ1IjpbMCw0LDYsNyw5LDEwLDExLDEyLDEzLDE0LDE2LDE3LDE4LDE5LDIxLDIyLDIzLDI0LDI1LDI2LDI3LDI5LDMwLDMxLDMyLDMzLDM1XSwicCI6WzIsMywzLDUsNCw3LDUsNyw2LDksNiwxMiw2LDE3LDYsMjIsNiwzMCw3LDksNywxNyw3LDIzLDcsMzEsOCw5LDgsMjIsOCwyOCw5LDksOSwxNyw5LDI3LDksMzksMTIsNSwxMiwxNiwxMiwzMiwxMiw0NCwxMiw1NiwxMyw1LDEzLDEzXSwidiI6W1siZmlyc3QiLDYsMjQsNF0sWyJhZnRlciIsMiw0LDhdXSwibiI6W3siayI6InIiLCJ3Ijo0LCJtIjpbWyJyb3dzIiwxLC0xLDBdXSwiaCI6MX0seyJrIjoiciIsInciOjQsIm0iOltbImVkZ2VzIiwyLC0xLDBdLFsicGFnZUluZm8iLDI2LC0xLDBdLFsibm9kZXMiLDMwLC0xLDBdXSwiaCI6MX0seyJrIjoibCIsInQiOjMsInciOjQsImYiOi0xfSx7ImsiOiJyIiwidyI6NCwibSI6W1siY3Vyc29yIiw0LDgsMF0sWyJub2RlIiw1LC0xLDBdXSwiaCI6MX0seyJrIjoiaSIsInMiOjh9LHsiayI6InIiLCJ3Ijo0LCJtIjpbWyJpZCIsNCw4LDBdLFsibmFtZSIsNiwtMSwwXSxbInRhZ3MiLDcsLTEsMF0sWyJwYXlsb2FkIiw4LC0xLDBdLFsibm90ZSIsOSwtMSwxXSxbImlubmVyIiwxMCwtMSwwXSxbIm1heWJlSW5uZXIiLDE1LC0xLDFdLFsiYW1vdW50cyIsMTgsLTEsMF0sWyJtYXliZUxpc3QiLDE5LC0xLDFdLFsibGlzdE9mTWF5YmUiLDIyLC0xLDBdLFsidGl0bGUiLDI1LC0xLDFdXSwiaCI6MX0seyJrIjoicyJ9LHsiayI6ImwiLCJ0Ijo2LCJ3Ijo0LCJmIjotMX0seyJrIjoieSJ9LHsiayI6Im8iLCJ0Ijo2LCJ6IjoxfSx7ImsiOiJyIiwidyI6NCwibSI6W1siZGVwdGgiLDExLDEsMF0sWyJ3ZWlnaHRzIiwxMiwtMSwwXSxbImxhYmVsIiwxNCwtMSwxXV0sImgiOjF9LHsiayI6ImkiLCJzIjoxfSx7ImsiOiJsIiwidCI6MTMsInciOjQsImYiOjh9LHsiayI6ImYiLCJzIjo4fSx7ImsiOiJvIiwidCI6NiwieiI6MX0seyJrIjoibyIsInQiOjE2fSx7ImsiOiJyIiwidyI6NCwibSI6W1sibGFiZWwiLDE3LC0xLDFdLFsiZGVwdGgiLDExLDEsMF1dLCJoIjoxfSx7ImsiOiJvIiwidCI6NiwieiI6MX0seyJrIjoibCIsInQiOjQsInciOjQsImYiOjh9LHsiayI6Im8iLCJ0IjoyMCwieiI6MX0seyJrIjoibCIsInQiOjIxLCJ3Ijo0LCJmIjo0fSx7ImsiOiJpIiwicyI6NH0seyJrIjoibCIsInQiOjIzLCJ3Ijo0LCJmIjotMX0seyJrIjoibyIsInQiOjI0fSx7ImsiOiJpIiwicyI6NCwiZyI6MX0seyJrIjoibyIsInQiOjYsInoiOjF9LHsiayI6InIiLCJ3IjoxLCJtIjpbWyJoYXNQcmV2aW91c1BhZ2UiLDI3LDEsMF0sWyJoYXNOZXh0UGFnZSIsMjcsMSwwXSxbInN0YXJ0Q3Vyc29yIiwyOCwtMSwxXSxbImVuZEN1cnNvciIsMjksLTEsMV1dLCJoIjoxfSx7ImsiOiJiIn0seyJrIjoibyIsInQiOjR9LHsiayI6Im8iLCJ0Ijo0fSx7ImsiOiJsIiwidCI6MzEsInciOjQsImYiOi0xfSx7ImsiOiJyIiwidyI6MSwibSI6W1siaWQiLDQsOCwwXV0sImgiOjF9XSwiZCI6MCwiaCI6ODEwOTgxMTUxfQ==";

/**
 * The query, prepared:
 *
 *     query($first: Int = 2, $after: UInt64) {
 *       rows(first: $first, after: $after) {
 *         edges {
 *           cursor
 *           node {
 *             id name tags payload note
 *             inner { depth weights label }
 *             maybeInner { label depth }
 *             amounts maybeList listOfMaybe title
 *           }
 *         }
 *         pageInfo { hasPreviousPage hasNextPage startCursor endCursor }
 *         nodes { id }
 *       }
 *     }
 */
export const rowsQuery: PqlTypedQuery<RowsVariables, RowsData> = /* @__PURE__ */ pqlQuery(rowsArtifact);
