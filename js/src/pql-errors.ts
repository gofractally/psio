// pql-errors.ts — the errors of pql, in a module of their own so that the
// typed run time (pql-runtime.ts) and the rest (pql-wire.ts and what builds
// on it) throw the same classes without either importing the other.

/** The base of every error the pql modules throw (besides `GraphqlParseError` from `parseGraphql`). */
export class PqlError extends Error {
  constructor(message: string, options?: { cause?: unknown }) {
    super(message, options);
    this.name = 'PqlError';
  }
}

/** An answer that cannot be read. */
export class PqlAnswerError extends PqlError {
  constructor(message: string, options?: { cause?: unknown }) {
    super(message, options);
    this.name = 'PqlAnswerError';
  }
}

/** Values a prepared query cannot be sent with: one is missing, null, or not a value of its parameter's type. */
export class PqlRequestError extends PqlError {
  constructor(message: string, options?: { cause?: unknown }) {
    super(message, options);
    this.name = 'PqlRequestError';
  }
}

/** An artifact that is not one. */
export class PqlArtifactError extends PqlError {
  constructor(message: string, options?: { cause?: unknown }) {
    super(message, options);
    this.name = 'PqlArtifactError';
  }
}
