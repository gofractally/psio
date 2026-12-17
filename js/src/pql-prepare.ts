// pql-prepare.ts — the build-time entry (`psio/pql-prepare`): what a build
// script needs to prepare a page's queries, and nothing a page ships. It
// compiles (the GraphQL parser, the pql compiler, the PSSZ codec); what it
// writes needs `psio/pql-runtime` only. tools/pql-prepare.mjs is this, as a
// command (docs/pql.md, section 12).

export { loadSchema, PqlCompileError, type PqlPrepareOptions, type PqlSchema } from './pql.js';
export { describeSchema } from './pql-text.js';
export { prepareArtifact, queryArtifact, artifactTypes, type PqlArtifactTypesOptions } from './pql-artifact.js';
export { PqlArtifactError, PqlError, type PqlArtifact } from './pql-prepared.js';
export {
  prepareTyped, typedArtifact, typedModule, typedPlan, typedTypes,
  type PqlTypedModuleOptions, type PqlTypedPrepared, type PqlTypedTypesOptions,
} from './pql-typed.js';
