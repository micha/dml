# SSH push and fetch

## Authority boundary

This document owns `python -m daggerml.ssh_transfer`, deployment of its
restricted OpenSSH endpoint, and the request and reply framing.
[Commit transfer](transfer.md) owns the binary bundle and repository receive rules;
[tracked scale handoff](recorded-scale-transfer.md) owns exact request and
result selection and local publication. This command is frozen transitional
compatibility under the
[entry-point lifecycle policy](README.md#transfer-entry-points-and-compatibility).
New incremental SSH workflows use [`dml`](cli.md) or
[`daggerml.incremental_sync`](incremental-sync.md), a separate wire profile.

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
| `push LOCAL_REPO HOST REMOTE_REF EXPECTED --source-id ID` | Export the exact commit ID instead of resolving a local head. |
| `push-receipt LOCAL_REPO SOURCE_ID HOST REMOTE_REF EXPECTED OPERATION_ID [--save-lookup FILE]` | Export the exact commit ID and request [receipted guarded publication](transfer.md#receipted-guarded-publication). A successful exact retry reports the original selection without publishing again. |
| `lookup-receipt HOST FILE` | Query a [historical receiver receipt](transfer.md#read-only-push-receipt-lookup) using the saved operands. It needs no local repository or bundle and reports the original selected ID on exact match. |
| `fetch HOST REMOTE_REF LOCAL_REPO REMOTE_LABEL EXPECTED [--source-id ID]` | Export the selected remote head. If a source ID is supplied, require the returned bundle root to match it. The local receiver applies [guarded tracking receive](transfer.md#guarded-tracking-receive) to `(REMOTE_LABEL, REMOTE_REF)`, allowing remote rewinds without moving any local head. |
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

Push and fetch transfer one ref in one direction using a full commit bundle.
Tip and receipt lookup do not transfer a bundle. Neither endpoint holds a
repository write transaction open during network I/O.
The receiver starts publication only after the complete input frame and end of
input. A push truncated before the full request reaches the receiver cannot
publish. A push can publish before the client sees its reply. After OpenSSH
starts, an absent, incomplete or invalid push reply (including one followed by
a nonzero SSH exit) is reported as `transport: outcome_unknown`. That status
is conservative: the request might not have reached the server. A lost reply
does not undo a committed push. The client never retries. To allow a later
lookup, pass `--save-lookup FILE` on the first `push-receipt`. The client saves
the [lookup operands](transfer.md#filesystem-sync-example) using the exact
exported bytes before starting OpenSSH. Saving failure stops the push.
`lookup-receipt` uses the same file; use the original receiver identity. A
missing receipt or missing receiver can report `remote: not_found`; this is
not proof of push failure. Local file errors are reported under `operands:`.
[Explicit push retry](transfer.md#receipted-guarded-publication) remains an
alternative when the original bundle can still be exported. For an ordinary
`push`, a new `tip` reads the current value but cannot establish whether the
earlier push committed. A failed fetch, tip, or lookup exchange without an
authoritative reply reports `transport: transport_error`. The client only
attempts a fetch import after receiving a complete, successful response and
clean SSH exit. Exact fetch checks the returned bundle header and selected
root before opening the local repository. An invalid header reports
`transport: transport_error`; a different root reports `source: invalid_state`.
The client does not issue a separate tip request or change the fetch wire
frame, so the same restricted endpoint handles both forms.

`--timeout SECONDS` (default 120) bounds the SSH subprocess, including the
exchange, not local bundle export or local import. A timeout after a push starts
is also outcome unknown. Storage and wire limits do not bound CPU, peak memory,
or concurrent sessions.

## Recorded scale handoff example

The checkout's `push-scale-request` and `fetch-scale-result` commands use the
ordinary SSH push and fetch operations, not additional endpoint operations.
They take `--ssh-config PATH` and `--timeout SECONDS` after the subcommand.
See the [exact selection contract](recorded-scale-transfer.md#exact-request-and-result-transfer)
and the [SSH walkthrough](../../README.md#hand-off-a-saved-scale-request-over-ssh).

### Tracked scale publication receipts

The [tracked receipt contract](recorded-scale-transfer.md#tracked-scale-publication-receipts)
is shared with the filesystem path workflow. Local publication and retries
start no OpenSSH session and do not resolve a remote push's `outcome_unknown`.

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

A permitted identity can read and push to **any** named head and query
receipts in that repository; there is no per-ref authorization. Use separate isolated endpoints for different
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

- **Request:** The operation is push (`1`), fetch (`2`), tip (`3`), receipted
  push (`4`), or receipt lookup (`5`). The remaining header fields are the
  2-byte ref length and 4-byte bundle length. The header is followed by the
  named head's 1–128 [ASCII name bytes](objects.md#names-and-canonical-ordering).
  Operations `1`, `4`, and `5` then have a one-byte expectation tag (`0` for
  absence; `1` followed by 16 raw ID bytes for a tip). Operations `4` and `5`
  then have a one-byte operation ID length followed by that many (1–128) ASCII
  name bytes. A 28-byte to 64-MiB DMLB bundle follows either push's fields.
  Fetch, tip, and receipt lookup require zero bundle length. Lookup ends with
  the 16 raw bytes of the selected root ID and 32 raw SHA-256 digest bytes; the
  receipt profile is fixed by the opcode. Fetch and tip have no other fields.
  The server rejects truncation, trailing bytes or malformed framing before
  opening the repository.
- **Reply:** The reply kind is success (`0`), core rejection (`1`), or framing
  rejection (`2`). The remaining header field is the 4-byte payload length.
  Success carries the 16 raw ID bytes for push, tip or lookup, or a 28-byte to
  64-MiB bundle for fetch. A core rejection carries one known non-success C
  status name in ASCII (1–32 bytes); a framing rejection has no payload. The
  client rejects invalid sizes, unknown kinds/statuses, truncation and trailing
  bytes. A push acknowledgment must name the root in the sent bundle; a lookup
  acknowledgment must name the requested root. For any reply to be authoritative
  the OpenSSH process must exit normally with status zero.

An older endpoint rejects an unknown operation as malformed framing, reported
as `remote: protocol_error`. There is no downgrade: lookup never sends a push
or queries the current head as a fallback. Adding lookup does not change
operations `1` through `4`, the forced command token, or host key and client
authentication requirements.
