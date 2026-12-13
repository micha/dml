"""Host event plumbing for the native, process-independent outcome reducer."""

from . import core
from ._sync_files import SyncError

class SessionOutcome:
    def __init__(self):
        self.handle = core.sync_outcome_open()
        self.on_attempt = None

    def info(self):
        return core.sync_outcome_info(self.handle)

    def event(self, event):
        core.sync_outcome_event(self.handle, event)

    def request(self, operation):
        if self.on_attempt is not None:
            # Ask the same native classifier before the persistent first-write
            # hook. A failed hook must not manufacture an attempted wire write.
            probe = core.sync_outcome_open()
            try:
                core.sync_outcome_request(probe, operation)
                mutation = core.sync_outcome_info(probe)["attempted"]
            finally:
                core.sync_outcome_close(probe)
            if mutation:
                callback, self.on_attempt = self.on_attempt, None
                callback()
        core.sync_outcome_request(self.handle, operation)

    def reply(self, result):
        published = result.get("published", True) if isinstance(result, dict) else True
        core.sync_outcome_reply(self.handle, None, False, published)

    def rejection(self, status, *, terminal=False):
        core.sync_outcome_reply(self.handle, status, terminal)
        return self.info()["failure"] != "ok"

    def finish(self):
        if not self.info()["finalized"]:
            self.event("finish")
        return self.info()

    def failure(self, context, error=None, *, expired=False):
        if not self.info()["finalized"]:
            self.event("timeout" if expired else "cancel" if isinstance(error, (KeyboardInterrupt, SystemExit))
                       else "framing" if isinstance(error, SyncError) and error.status == "protocol_error"
                       else "transport")
        # Failure evidence is already sticky; FINISH follows host cleanup/reaping.
        # Preserve the existing public transport exception family while native
        # inspection retains the independent service failure and remote outcome.
        failure = SyncError("outcome_unknown" if self.info()["uncertain"] else "transport_error", context)
        cleanup_error = getattr(error, "cleanup_error", None)
        if cleanup_error is not None:
            failure.cleanup_error = cleanup_error
        return failure
