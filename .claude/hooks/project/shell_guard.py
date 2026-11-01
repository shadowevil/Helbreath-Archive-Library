"""PreToolUse Bash|PowerShell, project-owned rules (not the ticket system's; those are in ../tickets/). A typed
command line can execute a project CLI, so the call runs rules/execute/: P1, a filed finding carries its rank
(log-only). Rows go to build/hooks/project/hits.jsonl. This never prints, never denies, and any error exits 0.

    python -I -S -B .claude/hooks/project/shell_guard.py --self-test   (writes nothing)
"""
import os
import sys

# python -I leaves the script's own directory off sys.path; hooklib/ and rules/ import from it, first
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

ACTIONS_FOR_TOOL = {"Bash": ("execute",), "PowerShell": ("execute",)}


def rule_modules():
    """Each action's rule modules, in order (the runner and the self-test both read it)."""
    from rules.execute import p1_ticket_rank
    return {"execute": (p1_ticket_rank,)}


def main():
    try:
        from hooklib import runner
        runner.main_tool(ACTIONS_FOR_TOOL, rule_modules())
    except SystemExit:
        raise
    except BaseException:
        pass  # a broken rule library must never block, print or fail a tool call
    sys.exit(0)


if __name__ == "__main__":
    if "--self-test" in sys.argv:
        sys.dont_write_bytecode = True
        from hooklib import selftest
        sys.exit(selftest.main())
    main()
