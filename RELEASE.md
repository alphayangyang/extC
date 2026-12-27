# Alpha releases

[VERSION](VERSION) supplies the compiler and package version. During alpha
development, language rules, library APIs and driver flags may change. Record
migration steps in [CHANGELOG.md](CHANGELOG.md). Generated C is an implementation
detail. Binary targets are glibc Linux x86-64 and Windows x64 (MinGW-w64 GCC).
macOS is a source CI target pending native validation. A C toolchain is
required even when using the prebuilt compiler.

## Prepare a candidate

1. Review the changes since the previous release. Confirm public file scope,
   license notices and any compatibility notes. Update `VERSION`, the changelog
   and the two README files for the candidate. Commit the candidate before
   packaging.
2. Verify the [CI matrix](.github/workflows/ci.yml) at the candidate commit.
   Record the full regression results separately, including skipped checks,
   known limitations and any differences from the previous release.
3. Run **Prepare release artifacts** manually on that revision. The
   [workflow](.github/workflows/release.yml) has read-only repository access.
   It builds a source archive, tests a clean extraction, builds the Linux
   package and runs the installed compiler from outside the extracted tree.
   To reproduce on Linux x86-64 in a clean checkout, run
   `CC=gcc bash .github/scripts/package.sh`.
   On Windows the workflow extracts a clean Git archive, runs
   `python tools/windows.py --package` with native Python and MinGW-w64 GCC,
   verifies the unpacked ZIP and runs both public test modes.
4. Download and unpack each workflow artifact into its own directory. In that directory, run
   `sha256sum --check SHA256SUMS`. Compare `REVISION` to the reviewed commit,
   and inspect the contents of all three archives.
5. After approval, tag that exact commit as `v<version>` and publish the three
   archives, `REVISION`, checksums, release notes and supported platforms. Combine the checksum lists with a single matching REVISION entry.
   Tagging and publishing are separate manual decisions.

## Try an extracted package

On Linux, for the source archive, run `make -j4` and `make check` in its top directory.
For the binary archive, keep `bin/` and `stdlib/` together under the same
prefix. From that prefix, run `./bin/extc --version` and add its `bin/`
directory to your PATH. See [README.md](README.md) for a first program.

## Public branch scope

Run `python3 tools/check_distribution.py --all-history` in a complete public
checkout before distribution. This checks every commit reachable from local
refs and HEAD, including the initial snapshot. For a narrower review after
a release, use `--since <ancestor>`.

Inspect file contents, commit metadata and the release archives separately.
Keep private development history in a separate repository. Deleting files
from the latest snapshot leaves earlier commits accessible.
