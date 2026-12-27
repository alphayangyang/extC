# Reporting a security concern

Please report sensitive bugs privately. Examples include a miscompilation
that bypasses a required check and a memory safety failure in generated code.

Use **Security → Report a vulnerability** on the project's GitHub page if
available. If that option is unavailable, ask the maintainer for a private
contact channel in a public issue without describing the bug.

Include the affected version or commit, operating system, C toolchain,
backend and build flags. Share the smallest reproducer you can provide
privately and remove unrelated personal data. Describe the expected check
or behavior and what you observed.

During alpha development, fixes target the current development line. Older
alpha releases have no guaranteed backports. For routine diagnostics or
feature requests, see [CONTRIBUTING.md](CONTRIBUTING.md).
