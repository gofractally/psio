// pql-client.ts — GraphQL text in, GraphQL JSON out, over a transport that
// carries bytes (the port of `Client` in rust/psio/src/graphql/service.rs).
//
// It is a module of its own because it needs both the compiler (pql.ts) and
// introspection (pql-introspection.ts, which itself compiles with pql.ts):
// kept in pql.ts it made the two import each other.

import {
  PqlAnswerError, PqlCompileError, PqlSchemaError, compileQuery, loadSchema, readAnswer, type PqlQuery, type PqlSchema,
} from './pql.js';
import { describeError, requestError, type PqlVariables } from './pql-wire.js';
import { introspect, isIntrospection } from './pql-introspection.js';
import type { PsszCustomHandlers } from './pssz.js';

/** What a `PqlClient` asks its transport to send. */
export type PqlPost =
  /** Fetch the service's published schema bytes. */
  | { kind: 'schema' }
  /** Send this request body and return the answer bytes. */
  | { kind: 'query'; body: Uint8Array };

export type PqlTransport = (what: PqlPost) => Promise<Uint8Array>;

export interface PqlClientOptions {
  /** Write every 64-bit integer as a JSON number (`PqlReadOptions.plain`). */
  plain?: boolean;
  /** Handlers of the custom scalars, for every query. */
  handlers?: PsszCustomHandlers;
}

export interface PqlRunOptions {
  operationName?: string | null;
  variables?: PqlVariables;
}

/** What `PqlClient.tryGraphql` has for a query. */
export type PqlOutcome =
  /** The GraphQL response. */
  | { kind: 'answer'; json: string }
  /** The query does not compile against the service's schema: the reason. Nothing was sent. */
  | { kind: 'notCompiled'; message: string; error: PqlCompileError };

/**
 * GraphQL text in, GraphQL JSON out, over a transport that carries bytes.
 *
 * It keeps the service's schema once it has it, compiles each query against
 * it, and reads the answer. When the service says the query was compiled for
 * other field definitions (it was upgraded), the schema is fetched again and
 * the query compiled again, once.
 *
 * An introspection query (`isIntrospection`) is answered here, from the
 * schema held (`introspect`): nothing but the schema is fetched for it.
 */
export class PqlClient {
  private published: PqlSchema | null = null;

  constructor(private readonly transport: PqlTransport, private readonly options: PqlClientOptions = {}) {}

  /** The schema in use, if one was fetched. */
  get schema(): PqlSchema | null {
    return this.published;
  }

  /**
   * Runs `text`. The result is always a GraphQL response: `{"data":...}`,
   * with `"errors"` when fields failed, or `{"errors":[...]}` when the query
   * does not compile or the service refused it. It rejects for a failure of
   * the transport (whatever the transport threw), a schema that cannot be
   * read (`PqlSchemaError`) or an answer that cannot be read
   * (`PqlAnswerError`).
   */
  async graphql(text: string, options?: PqlRunOptions): Promise<string> {
    const outcome = await this.tryGraphql(text, options);
    return outcome.kind === 'answer' ? outcome.json : requestError(outcome.message);
  }

  /**
   * `graphql`, telling a query that does not compile apart from one that was
   * answered: a caller with another way to send the text can then use it.
   */
  async tryGraphql(text: string, options?: PqlRunOptions): Promise<PqlOutcome> {
    const handlers = this.options.handlers;
    for (let attempt = 0; attempt < 2; ++attempt) {
      if (!this.published) this.published = await this.fetchSchema();
      const schema = this.published;
      // A question about the schema is answered from the schema: the
      // service has nothing that could.
      if (isIntrospection(text)) return { kind: 'answer', json: introspect(schema, text, { variables: options?.variables }) };
      let query: PqlQuery;
      try {
        query = compileQuery(schema, text, { ...options, handlers });
      } catch (e) {
        if (!(e instanceof PqlCompileError)) throw e;
        // A query that does not compile against a stale schema may compile
        // against the current one: ask before refusing it.
        if (attempt === 0 && !(await this.isCurrent())) continue;
        return { kind: 'notCompiled', message: e.toString(), error: e };
      }
      const answer = await this.transport({ kind: 'query', body: query.request });
      if (answer instanceof Uint8Array && answer.length === 1 && answer[0] === 2) {
        // The service was upgraded since the schema was fetched: get the
        // new one and compile again. If it publishes the schema already
        // held, compiling again would change nothing.
        if (attempt === 0 && !(await this.isCurrent())) continue;
        return {
          kind: 'answer',
          json: requestError(
            'the service refused the query as compiled for other field definitions than the ones it publishes',
          ),
        };
      }
      return { kind: 'answer', json: readAnswer(schema, query, answer, { handlers, plain: this.options.plain }) };
    }
    throw new PqlAnswerError("the service's schema changed while the query was being sent");
  }

  private async fetchSchema(): Promise<PqlSchema> {
    const bytes = await this.transport({ kind: 'schema' });
    try {
      return loadSchema(bytes);
    } catch (e) {
      throw new PqlSchemaError(`the service's schema cannot be read: ${describeError(e)}`, { cause: e });
    }
  }

  /** Whether the schema held is the one the service publishes now. When it is not, the new one replaces it. */
  private async isCurrent(): Promise<boolean> {
    const fresh = await this.fetchSchema();
    const current = this.published !== null && this.published.hash === fresh.hash;
    this.published = fresh;
    return current;
  }
}
