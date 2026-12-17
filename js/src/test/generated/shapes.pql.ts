// Generated from a prepared pql query (pql-prepare). Do not edit.

import { pqlQuery, type PqlTypedQuery } from "../../pql-runtime.js";

/** The variables of the query: what `request` takes. */
export type ShapesVariables = Record<string, never>;

/** The data of the answer: what `read` gives as `data`. */
export interface ShapesData {
  /** A circle, a square, a circle. */
  shapes: ({
    __typename: "Circle";
    radius: number;
  } | {
    __typename: "Square";
    side: number;
    area: bigint;
  })[];
  /** A circle, a square, a circle. */
  circles: ({
    radius: number;
  } | {})[];
}

/** The prepared query as `pqlQuery` takes it (for a page that reads scalars of its own: `pqlQuery(shapesArtifact, { scalars })`). */
export const shapesArtifact =
  "cHFsYQEoAAAAcAEAABAAAAAEEAkAAEACAP8PAAABQAMA/w8AAAEABBADAABAAQAAABXnJF2Keo+qrwIAAHsiayI6WyJzaGFwZXMiLCJfX3R5cGVuYW1lIiwicmFkaXVzIiwiX190eXBlbmFtZSIsInNpZGUiLCJhcmVhIiwiY2lyY2xlcyIsInJhZGl1cyJdLCJ1IjpbMCw0LDUsOCw5LDEwLDExLDE1XSwicCI6WzIsMywzLDIxLDMsMzIsNCwyMSw0LDMyLDQsMzcsNiwzLDcsMjFdLCJ2IjpbXSwibiI6W3siayI6InIiLCJ3Ijo0LCJtIjpbWyJzaGFwZXMiLDEsLTEsMF0sWyJjaXJjbGVzIiw5LC0xLDBdXSwiaCI6MX0seyJrIjoibCIsInQiOjIsInciOjQsImYiOi0xfSx7ImsiOiJ2IiwibSI6W1siQ2lyY2xlIiwzXSxbIlNxdWFyZSIsNl1dLCJ1IjoxfSx7ImsiOiJyIiwidyI6NCwibSI6W1siX190eXBlbmFtZSIsNCwtMSwwXSxbInJhZGl1cyIsNSw4LDBdXSwiaCI6MX0seyJrIjoicyJ9LHsiayI6ImYiLCJzIjo4fSx7ImsiOiJyIiwidyI6NCwibSI6W1siX190eXBlbmFtZSIsNCwtMSwwXSxbInNpZGUiLDcsNCwwXSxbImFyZWEiLDgsOCwwXV0sImgiOjF9LHsiayI6ImkiLCJzIjo0fSx7ImsiOiJpIiwicyI6OH0seyJrIjoibCIsInQiOjEwLCJ3Ijo0LCJmIjotMX0seyJrIjoidiIsIm0iOltbIkNpcmNsZSIsMTFdLFsiU3F1YXJlIiwxMl1dLCJ1IjoxfSx7ImsiOiJyIiwidyI6MSwibSI6W1sicmFkaXVzIiw1LDgsMF1dLCJoIjoxfSx7ImsiOiJyIiwidyI6MSwibSI6W10sImgiOjF9XSwiZCI6MCwiaCI6ODEwOTgxMTUxfQ==";

/**
 * The query, prepared:
 *
 *     {
 *       shapes {
 *         ... on Circle { __typename radius }
 *         ... on Square { __typename side area }
 *       }
 *       circles: shapes {
 *         ... on Circle { radius }
 *       }
 *     }
 */
export const shapesQuery: PqlTypedQuery<ShapesVariables, ShapesData> = /* @__PURE__ */ pqlQuery(shapesArtifact);
