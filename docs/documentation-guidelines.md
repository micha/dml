# Documentation Writing Guidelines

Status: Active guidance.

This document defines how repository docs should be written and maintained.

## 1. Goals

- Keep docs accurate, scannable, and easy to maintain.
- Keep one clear source of truth per concept.
- Minimize drift by referencing authoritative docs instead of duplicating rules.

## 2. Source-of-Truth Rules

- Assign each important concept to one authoritative document.
- In non-authoritative docs, link to the authority instead of mirroring details.
- Only restate behavior outside the source-of-truth doc when needed for local
  readability.
- If behavior differs from the source of truth, document only the exception.

## 3. Authority Boundary Section

Major spec docs should include an "Authority boundary" section near the top.

Use this pattern:

- "This document is authoritative for <owned topics>."
- "For <other topic>, see <authoritative doc>."

Keep this section short and explicit.

## 4. Normative vs Informative Content

- Mark normative behavior clearly.
- Mark examples, sketches, and pseudocode as informative.
- Use RFC 2119 keywords (MUST, SHOULD, MAY) only for normative requirements.

## 5. Cross-References

- Prefer direct file + section references (for example,
  `docs/spec/objects.md#names-and-canonical-ordering`).
- Reference concepts where they are defined, not where they are merely used.
- When replacing duplicated text, keep a concise local summary and point to the
  authoritative section.

## 6. Writing Style

- Use precise language and stable terminology.
- Prefer short sections and bullet lists.
- Keep examples concrete and minimal.
- Avoid vague words like "usually" or "generally" when requirements are strict.
- Keep tense and wording consistent across related docs.

## 7. Change Process

When behavior changes:

1. Update the authoritative document first.
2. Update dependent docs to reference the new/updated section.
3. Remove stale mirrored guidance.
4. Add exception notes only where behavior intentionally differs.

When adding a new concept:

1. Decide and document the source-of-truth location.
2. Add or update authority-boundary references in related docs.
3. Update the concept ownership table in `docs/spec/README.md` if it affects
   spec navigation.

## 8. Consistency Checklist

Before finishing doc changes, verify:

- Each concept has one clear source of truth.
- No duplicated normative rules exist across docs.
- Authority boundary sections are present and up to date.
- Cross-references point to correct files/sections.
- Exceptions are explicit, minimal, and justified.

## As-built visualization maintenance

`docs/lmdb-entity-diagram.html` is the maintained, informative visualization of
**currently implemented LMDB storage**, not a proposed model or a normative schema.
The as-built contracts in `docs/spec/` remain authoritative for technical behavior.

- Review and update the diagram in the same change when implemented key families,
  persisted entities, packed fields, storage-ID hash inputs, reference relationships,
  cardinalities, schema version or displayed validation/ownership boundaries change.
  Changes to application roles need a diagram update only if they affect its displayed
  claims or storage model.
- Verify against maintained native sources/public headers, relevant tests and the
  owning as-built contracts, not old draft specs, design plans or enum names alone.
  Do not draw planned entities or unsupported APIs as implemented.
- Distinguish native persisted objects, embedded fields, mutable refs and metadata.
  Application-level DAG conventions are not additional native entity types; transport
  files and external resources are not LMDB entities merely because they describe them.
- Keep the HTML a single self-contained offline file, including its styles/scripts.
  Repository-local authority/source links are allowed; no CDN/runtime dependency.
- Verify the diagram's scope and links when changing it or its storage model. These
  checks do not replace semantic review of fields, relationships and boundary claims.
  Check browser behavior when changing rendering or interactions.

## 9. Current Canonical Ownership (Spec Suite)

The [as-built specification map](spec/README.md#concept-ownership) lists the
owners of implemented behavior. Record agreed but unimplemented direction in
[design decisions](design-decisions.md). The [local archive](archive/README.md),
including the [historical draft](archive/spec/overview.md), and the
[design archive](https://github.com/micha/dml/tree/archive/dml-design) provide
historical, non-normative context, not implementation contracts or current gates.
