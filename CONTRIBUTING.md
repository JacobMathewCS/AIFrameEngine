# Contributing

Please discuss substantial changes before replacing a working model or rendering path.
Keep experimental behavior opt-in and preserve a measured baseline.

## Branches and permissions

| Branch | Purpose |
| --- | --- |
| `main` | Stable code explicitly approved for release by the project owner. |
| `staging` | Integration and testing. Target all development pull requests here. |
| `feature/*` | New functionality, experiments and supporting tests. |
| `fix/*` | Bug fixes and regression tests. |
| `docs/*` | Documentation and workflow guidance. |

These rules apply to people and coding agents. Make changes on development
branches, including setup and documentation changes. Never commit or push
directly to `staging` or `main`, force-push either branch, or bypass protections.
**Only the project owner merges pull requests, manually on GitHub.** Do not
enable auto-merge. Passing checks or approving a feature does not approve a release.

## Development and review

1. Check your branch and working tree. Preserve unrelated changes. Start from
   up-to-date `staging` and use a lowercase, hyphenated branch description.
2. Make one focused change, add relevant tests and update affected documentation.
   Add an entry to the [changelog](docs/CHANGELOG.md) in the same PR. Record the
   date, author, branch, scope, reason, checks actually run and known limitations.
3. Review the diff and stage only intended files. Use a short imperative commit
   message with a prefix such as `feat:`, `fix:`, `docs:`, `test:`, `perf:`,
   `refactor:` or `chore:`.
4. Push the development branch and open a PR **against `staging`**. Describe the
   change, motivation, test results, skipped checks and limitations. Request review
   and resolve feedback. Leave the merge to the owner.
5. For dependent changes, wait for the owner to merge the preceding PR. Fetch and
   verify the integrated result on `staging` before branching for the next change.

Example from a clean checkout (if local `staging` is missing, replace the first
`git switch staging` with `git switch --track origin/staging`):

```sh
git status --short --branch
git fetch origin
git switch staging
git pull --ff-only origin staging
git switch -c docs/update-contributing
# Edit the guide and changelog, then check examples and links.
git diff --check
git add CONTRIBUTING.md docs/CHANGELOG.md
git diff --cached --check
git diff --cached
git commit -m "docs: clarify contributor onboarding"
git push -u origin docs/update-contributing
gh pr create --base staging --head docs/update-contributing
```

If a fast-forward fails, stop and inspect the divergence. Resolve conflicts on
the development branch, preserve both contributors' work and changelog entries,
and repeat the relevant checks. Ask the owner about uncertain resolutions.

## Release review

Stop and ask for explicit owner authorization before opening a release PR or
taking any other action that would change `main`. After integration testing,
review [release status](docs/RELEASE_STATUS.md) and the full `staging` diff.
Only an authorized release PR goes from `staging` to `main`. The owner reviews
the results and merges it manually on GitHub. Tags, binaries and model
distribution require separate approval.

## Validation and publication

For documentation-only changes, check examples, links and consistency. For
runtime or build changes:

1. Provision dependencies using [dependency setup](external/README.md) and [model setup](models/README.md).
2. Build and run CTest in Release and Debug on Windows x64.
3. The public source release includes native tests. Local diagnostic Python suites
   are not part of this release; do not infer their coverage from launcher CI.
4. Add deterministic regression coverage for scheduler, crop, control or identity changes.
5. For GPU changes, report hardware, resolution, model precision, test duration, frame
   pacing and artifacts. Distinguish submissions from displayed events and physical scanout.

Never publish model weights, SDK binaries, credentials, raw gameplay captures,
profiler traces, device enrollment records, local receipts or personal paths.
Redact window titles and usernames from logs. Get explicit permission for each
gameplay capture; do not automate game selection or retries.
Do not describe a benchmark as a speedup without a comparable baseline.

Original project code is MIT licensed; see LICENSE. Dependency/model terms require
separate review, and must be retained when redistributing those components.
