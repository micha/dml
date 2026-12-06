# Historical documentation archive

## Authority boundary

This archive preserves historical drafts, completed migration ledgers, and design
and delivery records. It is **historical and non-normative**: its scope, authority
claims, API descriptions and recorded checks apply to their original context,
not to the current implementation or validation gate. Text is preserved except
for repaired paths and links.

For current implemented behavior, use the canonical [as-built specification](../spec/README.md).
[Design decisions](../design-decisions.md) records agreed but unimplemented
direction; the [validation policy](../validation-policy.md) owns current gates.

## Contents

- [Earlier draft specification](spec/overview.md): the seven-document historical
  design, not the current `docs/spec/` suite.
- [Remote push and fetch epic](epics/remote-push-fetch.md): Gen1 delivery scope and
  evidence for removed commands and APIs.
- [Python-to-Quint port ledger](python-to-quint-port.md): the completed migration
  of superseded Python checks.
- [Incremental sync design](incremental-sync-design.md): the original additive
  design and finite-model review record.
- [Repository and sync tool design](repo-sync-tool-design.md): the completed
  tooling and adapter delivery record.

The informative [incremental sync validation record](../incremental-sync-validation.md)
remains active outside this archive. Its dated measurements do not replace fresh
validation of later sources.
