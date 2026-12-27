# Contributing to wafex

Start a focused branch from the intended base and open a draft pull request. Keep generated output and local configuration out of the diff. Keep upstream licenses and attribution intact.

Describe the FEX revision, guest ISA, memory width, workload and expected CPU state. A change to External/FEX must link the matching wasys-dev/FEX PR. Run the host and snapshot lanes on the pinned gitlink.

The read-only PR workflow checks the proposed merge. Inspect the pr-gate summary and the individual jobs. Include the source commit and workflow link in review notes. A newer push needs fresh evidence. Independent changes can proceed on separate branches during CI.

Use a companion PR for cross-repository changes. Link both proposals and test the exact combination before merging dependencies first. Never use a moving branch as a release pin. Package publication is separate from PR testing.

## Validating a companion FEX change

Pin the reviewed SHA in a separate branch. For example, replace 123 with the fork PR number.

```sh
git submodule update --init External/FEX
git -C External/FEX fetch origin refs/pull/123/head
git -C External/FEX checkout --detach FETCH_HEAD
git add External/FEX
git diff --cached --submodule
```

The CI planner compares the merge tree with the PR base. Backend changes run native memory checks, the sanitizer suite matrix, host/V8 and SDK snapshot compilation. Remote fixture changes run the sanitizer suites. A gitlink, build system or unknown change also runs the GUI build. Documentation alone skips compilation. Every push to main runs all jobs. The manual lanes remain available for focused reproductions.
