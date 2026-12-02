# SSH push and fetch

## Authority boundary

This document owns `python -m daggerml.ssh_transfer`, deployment of its
restricted OpenSSH endpoint, the request and reply framing, and the recorded
scale handoff example over SSH. [Commit
transfer](transfer.md) owns the binary bundle and repository receive rules;
[repository and transactions](repository.md) owns the head and tracking namespaces.

## Commands

Both ends use the installed Python package and an already initialized
repository. The client starts OpenSSH with a fixed remote command token,
`dml-transfer-v1`. `HOST` is an SSH host name or alias (letters, digits, `.`, `_`,
`-`, starting with a letter or digit; at most 253 characters). Set the SSH user,
port and identity in trusted OpenSSH configuration. `--ssh-config PATH`, before
the subcommand, selects an alternate trusted configuration file. The client
requires strict host-key checking and non-interactive authentication; it disables
connection sharing, forwarding and PTY allocation.

| Command | Operation |
| --- | --- |
| `push LOCAL_REPO LOCAL_REF HOST REMOTE_REF EXPECTED` | Export the selected local head. The receiver applies [guarded fast-forward publication](transfer.md#guarded-publication) to the named remote head. |
| `fetch HOST REMOTE_REF LOCAL_REPO REMOTE_LABEL EXPECTED` | Export the selected remote head. The local receiver applies [guarded tracking receive](transfer.md#guarded-tracking-receive) to `(REMOTE_LABEL, REMOTE_REF)`, allowing remote rewinds without moving any local head. |
| `tip HOST REMOTE_REF` | Read the named remote head in one read transaction. It does not write objects or refs in either repository. An absent head fails with `not_found`; this status can also indicate missing objects when resolving a damaged ref. |

To advance a local head from a fetched tip, use the separate [local inspect
and apply example](../../README.md#inspect-and-apply-a-fetched-tip). It does not
start OpenSSH. For application-checked publication rather than a fast-forward,
see the [recorded scale handoff example](#recorded-scale-handoff-example).

`EXPECTED` is `absent` or the 32-digit hexadecimal ID of the expected
**destination** tip. No operation infers the expectation. A successful command
prints the selected commit ID as lowercase hex and exits zero. Failures exit
nonzero. `source`, `remote`, and `destination` errors identify where checks
failed; the framed rejection carries a status name, not local diagnostics. In
particular, a stale expectation and a non-fast-forward push can both report
`remote: invalid_state`.

Each request transfers one ref, in one direction, using a full commit bundle.
Neither endpoint holds a repository write transaction open during network I/O.
The receiver starts publication only after the complete input frame and end of
input. A push truncated before the full request reaches the receiver cannot
publish. A push can publish before the client sees its reply. After OpenSSH
starts, an absent, incomplete or invalid push reply (including one followed by
a nonzero SSH exit) is reported as `transport: outcome_unknown`. That status
is conservative: the request might not have reached the server. A lost reply
does not undo a committed push. The client never retries. Use a new `tip`
command to read the current value, not to establish whether that earlier push
committed. A failed fetch or tip exchange reports `transport: transport_error`
when it has no authoritative reply. The client only attempts a fetch import
after receiving a complete, successful response and clean SSH exit.

`--timeout SECONDS` (default 120) bounds the SSH subprocess, including the
exchange, not local bundle export or local import. A timeout after a push starts
is also outcome unknown. Storage and wire limits do not bound CPU, peak memory,
or concurrent sessions.

## Recorded scale handoff example

This section describes the checkout's `examples/recorded_calls.py` commands,
not additional endpoint operations. The [walkthrough](../../README.md#hand-off-a-saved-scale-request-over-ssh)
shows how to run them. The transport is data only.

- `push-scale-request` resolves the exact source-local plan and exports by its
  immutable request ID. The plan and its saved `main` edge are not exported;
  the request still includes its producer closure. Push uses the ordinary
  destination expectation and fast-forward guard and forbids `main` as the
  staging head. `work-scale` runs separately against the pinned request.
- `fetch-scale-result` requires the selected worker result ID and the expected
  local tracking tip or absence. A fetched bundle for a different result is
  rejected before import. The ordinary tracking receive validates the full
  bundle and updates only the named tracking ref and imported objects.
- `inspect-tracked-scale` checks the exact plan and tracking selection and
  reports the result's lineage and the plan's saved `main` expectation, not
  whether current `main` matches. `publish-tracked-scale` repeats the plan,
  tracking and lineage checks and checks current `main` in one local write
  transaction. Success sets `main` to the selected result and consumes only the
  plan pin; the tracking ref remains. Rejection leaves objects and refs as they
  were before publication. Neither command needs the worker online. Publication
  does not fast-forward by ancestry or rerun the computation.

### Tracked scale publication receipts

`publish-tracked-scale --receipt-ref REF` optionally acknowledges a local
publication with a retained receipt. Choose a fresh local ref before the first
attempt. `main`, the plan pin and the receipt ref must be distinct valid local
names. Tracking is a separate namespace; neither the remote label nor the
tracking name reserves a local head name.

- If the named receipt ref is absent, all first-publication guards still apply. In
  the same local transaction that sets `main` to the result and consumes the
  exact plan pin, publication creates the receipt ref and leaves tracking
  unchanged. If the transaction aborts, no receipt or other change commits.
- If the receipt ref is occupied, only a valid tracked receipt with all five
  operands matching acknowledges success. This returns the original result ID
  without updating any ref or object, even if `main` or tracking has moved, the
  plan pin has been reused, or collection has removed the original commits.
  It is not a claim about the current tip. An invalid, mismatched, or wrong-kind
  receipt at that ref rejects without changes.
- Without `--receipt-ref`, publication is one-shot. The presence of the result
  at `main` is not evidence of an earlier success, and a receipt cannot be
  added to acknowledge a publication made without one.

A receipt is a parentless ordinary commit with a single
`scale-tracked-publication-v1` tree entry identifying this operation and layout.
Its DAG has exactly five literal string bindings: `plan_ref`, `plan_commit`,
`remote_label`, `tracking_ref`, and `result_commit`. The result-ID literal is
also its root. Names use the [ASCII name profile](objects.md#names-and-canonical-ordering)
and IDs are 32 lowercase hexadecimal digits. `inspect REPO REF` reports these
fields along with the receipt's `commit` and `publication_kind`. IDs are
literals, not links: only the receipt graph is retained by its ref, not the
named plan, result, or saved history.

This is a source-local example convention, not a selection, proof of execution,
or provenance record. It trusts the source repository and does not authenticate
its author. The request and result bundles do not carry it, and a bundle-file
`publish-requested-scale` receipt is a different kind. No local publication or
retry starts OpenSSH or changes the meaning of a remote push's `outcome_unknown`.

## Deployment (informative)

Use a dedicated service account and an OpenSSH forced command bound to one
repository. For example, an administrator can authorize a key as follows in the
account's configured `authorized_keys` file (one line):

```text
restrict,command="/opt/dml/venv/bin/python -I -m daggerml.ssh_transfer serve /srv/dml/project" ssh-ed25519 <client-public-key>
```

Install the package in that interpreter, initialize `/srv/dml/project` before
serving it, and grant the account the repository access needed for LMDB locking,
reads, and writes. Use administrator-controlled interpreter, package, key
configuration, and repository path; do not derive any of these from
`SSH_ORIGINAL_COMMAND`. `serve` requires that variable to equal the fixed token
exactly and does not execute its contents. It uses the configured path only and
never initializes a repository. The client cannot send a server path, run a
shell, or request other operations through the endpoint.

Ensure **every** authentication path to the account is restricted. For example,
allow only keys with the forced command and `restrict` above; disable password
and keyboard-interactive login and do not allow other unrestricted credentials
or subsystems. Keep SSH environment and shell startup configuration under
administrator control; do not let the client set process-control variables.
Keep `PermitTunnel no`. If using an `sshd_config` `ForceCommand` instead of
per-key `command=`, separately disable forwarding, PTY and user RC scripts.
Verify the host key out of band and provision the client's known-hosts file
before connecting. See
[OpenSSH `sshd(8)`](https://man.openbsd.org/sshd.8#AUTHORIZED_KEYS_FILE_FORMAT) for
key restrictions and [`sshd_config(5)`](https://man.openbsd.org/sshd_config.5#ForceCommand)
for force-command options.

A permitted identity can read and push to **any** named head in that repository;
there is no per-ref authorization. Use separate isolated endpoints for different
trust domains and apply normal SSH session and resource limits. DML content IDs
are not authentication, and the bundle does not transfer URI-addressed resources.
There is no pull/merge, force push, pruning, multi-ref exchange, incremental
transfer, or remote execution API.

## Framing version 1

Both headers start with ASCII `DMLS`, one byte version (`1`), and one byte
operation or reply kind. Integers in these headers are unsigned big-endian.
The embedded [DMLB bundle](transfer.md#binary-format-version-1) is unchanged.
The SSH session carries exactly one request on stdin and one reply on stdout;
stderr is not part of the protocol.

- **Request:** The operation is push (`1`), fetch (`2`), or tip (`3`). The
  remaining header fields are the 2-byte ref length and 4-byte bundle length.
  The header is followed by the named head's 1–128 [ASCII name bytes](objects.md#names-and-canonical-ordering).
  A push then has a one-byte expectation tag (`0` for absence; `1` followed
  by 16 raw ID bytes for a tip), then a 28-byte to 64-MiB bundle. Fetch and tip
  require zero bundle length and have no expectation field. The server rejects
  truncation, trailing bytes or malformed framing before calling DML.
- **Reply:** The reply kind is success (`0`), core rejection (`1`), or framing
  rejection (`2`). The remaining header field is the 4-byte payload length.
  Success carries the 16 raw ID bytes for push or tip, or a 28-byte to 64-MiB
  bundle for fetch. A core rejection carries one known non-success C status name
  in ASCII (1–32 bytes); a framing rejection has no payload. The client rejects
  invalid sizes, unknown kinds/statuses, truncation and trailing bytes. A push
  acknowledgment must name the root in the sent bundle. For any reply to be
  authoritative the OpenSSH process must exit normally with status zero.
