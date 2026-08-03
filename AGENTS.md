# Agent Notes

Keep this repository small and direct.
Use lightweight build tools.
Compiling should be fast.
Don't hack things to work, do it properly.

## Editing Rules

- Prefer Makefile changes over shell scripts.
- Do not hide compiler, linker, patch, QEMU, or test failures. In particular,
  never use `--noinhibit-exec` or `|| true` on correctness-critical steps.

## Checkpoints

- Commit each coherent checkpoint with a descriptive title and a detailed
  body that explains the evidence, risk, verification, and rollback point.
