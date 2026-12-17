// Generated from a prepared pql query (pql-prepare). Do not edit.

import { pqlQuery, type PqlTypedQuery } from "../../pql-runtime.js";

/** The variables of the query: what `request` takes. */
export interface PageVariables {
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
export interface PageData {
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
        /** The row's bytes; empty for the first. */
        payload: Uint8Array;
        /** Null for every other row. */
        note: string | null;
      };
    }[];
    pageInfo: {
      hasNextPage: boolean;
      endCursor: bigint | null;
    };
  };
}

/** The prepared query as `pqlQuery` takes it (for a page that reads scalars of its own: `pqlQuery(pageArtifact, { scalars })`). */
export const pageArtifact =
  "cHFsYQE2AAAAcAEAAhEABAACMA0AAAMBhwAQBwABAAAQBAAAAAEAAwAEAAEQAgABAAMAAgAAAAAAAAACAAAAFp3xY6tDGkLbAgAAeyJrIjpbInJvd3MiLCJlZGdlcyIsImN1cnNvciIsIm5vZGUiLCJpZCIsIm5hbWUiLCJwYXlsb2FkIiwibm90ZSIsInBhZ2VJbmZvIiwiaGFzTmV4dFBhZ2UiLCJlbmRDdXJzb3IiXSwidSI6WzAsNCw2LDcsOSwxMCwxMSwxMiwxMywxNSwxNl0sInAiOlsyLDMsMyw1LDMsMTMsMywyMCwzLDI3LDMsMzAsMywzNSwzLDQzLDQsNSw0LDE2LDQsMjhdLCJ2IjpbWyJmaXJzdCIsNiwxMiw0XSxbImFmdGVyIiwyLDQsOF1dLCJuIjpbeyJrIjoiciIsInciOjQsIm0iOltbInJvd3MiLDEsLTEsMF1dLCJoIjoxfSx7ImsiOiJyIiwidyI6NCwibSI6W1siZWRnZXMiLDIsLTEsMF0sWyJwYWdlSW5mbyIsOSwtMSwwXV0sImgiOjF9LHsiayI6ImwiLCJ0IjozLCJ3Ijo0LCJmIjotMX0seyJrIjoiciIsInciOjQsIm0iOltbImN1cnNvciIsNCw4LDBdLFsibm9kZSIsNSwtMSwwXV0sImgiOjF9LHsiayI6ImkiLCJzIjo4fSx7ImsiOiJyIiwidyI6NCwibSI6W1siaWQiLDQsOCwwXSxbIm5hbWUiLDYsLTEsMF0sWyJwYXlsb2FkIiw3LC0xLDBdLFsibm90ZSIsOCwtMSwxXV0sImgiOjF9LHsiayI6InMifSx7ImsiOiJ5In0seyJrIjoibyIsInQiOjYsInoiOjF9LHsiayI6InIiLCJ3IjoxLCJtIjpbWyJoYXNOZXh0UGFnZSIsMTAsMSwwXSxbImVuZEN1cnNvciIsMTEsLTEsMV1dLCJoIjoxfSx7ImsiOiJiIn0seyJrIjoibyIsInQiOjR9LHsiayI6ImkiLCJzIjo0LCJnIjoxfV0sImQiOjAsImgiOjgxMDk4MTE1MX0=";

/**
 * The query, prepared:
 *
 *     query($first: Int = 2, $after: UInt64) {
 *       rows(first: $first, after: $after) {
 *         edges { cursor node { id name payload note } }
 *         pageInfo { hasNextPage endCursor }
 *       }
 *     }
 */
export const pageQuery: PqlTypedQuery<PageVariables, PageData> = /* @__PURE__ */ pqlQuery(pageArtifact);
