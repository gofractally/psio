// Generated from a prepared pql query (pql-prepare). Do not edit.

import { pqlQuery, type PqlTypedQuery } from "../../pql-runtime.js";

/** The variables of the query: what `request` takes. */
export interface RowVariables {
  /** `$id: UInt64!` */
  id: bigint | number;
}

/** The data of the answer: what `read` gives as `data`. */
export interface RowData {
  /** One row; null when there is none with that id. */
  row: {
    /** The row's key, and its cursor: beyond 2^53. */
    id: bigint;
    name: string;
  } | null;
  /** One row; null when there is none with that id. */
  missing: {
    /** The row's key, and its cursor: beyond 2^53. */
    id: bigint;
  } | null;
}

/** The prepared query as `pqlQuery` takes it (for a page that reads scalars of its own: `pqlQuery(rowArtifact, { scalars })`). */
export const rowArtifact =
  "cHFsYQEeAAAAcAEAAQkAAAADMAIAAIMAAAEAAzABAAWAAAABAAAA40AXa4fcem5cAQAAeyJrIjpbInJvdyIsImlkIiwibmFtZSIsIm1pc3NpbmciLCJpZCJdLCJ1IjpbMCwzLDQsNSw4XSwicCI6WzIsMywyLDE4LDIsMjEsMywzLDMsMjVdLCJ2IjpbWyJpZCIsMSwzLDhdXSwibiI6W3siayI6InIiLCJ3Ijo0LCJtIjpbWyJyb3ciLDEsLTEsMV0sWyJtaXNzaW5nIiw1LC0xLDFdXSwiaCI6MX0seyJrIjoibyIsInQiOjJ9LHsiayI6InIiLCJ3Ijo0LCJtIjpbWyJpZCIsMyw4LDBdLFsibmFtZSIsNCwtMSwwXV0sImgiOjF9LHsiayI6ImkiLCJzIjo4fSx7ImsiOiJzIn0seyJrIjoibyIsInQiOjZ9LHsiayI6InIiLCJ3IjoxLCJtIjpbWyJpZCIsMyw4LDBdXSwiaCI6MX1dLCJkIjowLCJoIjo4MTA5ODExNTF9";

/**
 * The query, prepared:
 *
 *     query($id: UInt64!) {
 *       row(id: $id) { id name }
 *       missing: row(id: 5) { id }
 *     }
 */
export const rowQuery: PqlTypedQuery<RowVariables, RowData> = /* @__PURE__ */ pqlQuery(rowArtifact);
