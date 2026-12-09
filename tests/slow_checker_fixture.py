"""Deterministic healthy scheduling overhead for the original late-fault control.

Only passed cases are delayed, outside Wire/session and worker deadlines. The
same full checker and assertions run; 25 completed prefix cases add 31.25 seconds,
so the former aggregate 30-second watchdog cannot accidentally pass on a fast VM.
Never installed and never selected by the public checker itself.
"""
import time

import check_remote_adapter as checker


if __name__ == "__main__":
    original_case = checker.Runner.case

    def delayed_case(self, name, function):
        original_case(self, name, function)
        time.sleep(1.25)

    checker.Runner.case = delayed_case
    raise SystemExit(checker.main())
