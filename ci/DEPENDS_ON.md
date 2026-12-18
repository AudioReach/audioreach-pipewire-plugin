# Building against a pull request of another repository (`Depends-on`)

This repository links against libraries of other AudioReach repositories
(`audioreach-pal`, and through it `audioreach-graphservices`). They come from
the SDK that `meta-audioreach` publishes, so a change that needs a matching
change in one of them can only be built after that change is merged, `SRCREV`
is bumped and a new SDK is published. With `Depends-on` the pre-merge build
builds the other pull request first and then builds this one against it:

```
Use the new PAL stream callback API

Needs the callback added to PAL so the plugin can stop polling.

Depends-on: AudioReach/audioreach-pal#153
```

Several lines are allowed and are built in the order written, so list a
dependency before whatever needs it. Without a `Depends-on` line the build is
what it always was.

## What happens

1. `ci/sync.sh` runs on the runner, before the build container starts. It reads
   the lines from the pull request description, checks them against
   `ci/dependencies.txt` and writes the accepted ones to `depends-on.txt` in
   the workspace.
2. `ci/build.sh`, right after `environment-setup-armv8-2a-qcom-linux`, takes
   each line in turn: it fetches `refs/pull/<number>/head` of that repository
   (logging the commit) and runs the `ci/build.sh` of the dependency, with the
   workspace of the dependency and an empty environment, so that neither this
   repository's build options nor anything else of the job reaches it. The
   dependency finds the same SDK, so it builds exactly as in its own CI.
3. Everything the dependency installed in its `build/` is copied twice: into
   the SDK (`$SDKTARGETSYSROOT`), so that headers, `.pc` files, libraries,
   binaries and configuration are found when this repository is configured,
   and into `build/` of this repository, which is the artifact of the job. The
   build of this repository then continues as before.
4. The image job runs `ci/files_to_copy.sh`, which copies `build/` into the
   rootfs of the image, without development files, so what the dependency
   built reaches the image together with the output of this repository. The
   log of the job lists every file copied. The dependency's own
   `files_to_copy.sh` is not run, because it is written for the image job.

The SDK is the one the job installed for itself and is removed with the job. No
SDK is rebuilt or published, no workflow of the dependency is started, and
`meta-audioreach` and `SRCREV` are not touched.

## The allowlist

`ci/dependencies.txt` lists, one `owner/repo` per line, the repositories a pull
request may depend on. No repository name is written into any script.

* It is read from the **base branch** of the pull request, never from the pull
  request itself, so a pull request cannot allow-list a repository for itself.
  The pull request that first adds the file therefore cannot use `Depends-on`.
* A missing or empty file turns the feature off: `Depends-on` lines are
  ignored with a warning.

## Lines and results

A line is `Depends-on: owner/repo#number` at the start of a line, in any case.
Lines in fenced code and in HTML comments are ignored.

| Description | Result |
| --- | --- |
| no line | nothing changes |
| malformed line | warning, line ignored |
| repository not in the allowlist | warning, skipped, nothing of it is fetched or run |
| the same pull request twice | built once |
| two pull requests of one repository | CI fails |
| this repository itself | CI fails |
| allowed repository, no such pull request | CI fails |
| build of a dependency fails | CI fails |

Editing the description starts the build again (`edited` trigger of
`pre_merge_build.yml`), but only when `Depends-on` is in the old or the new
text. A dependency that gets a new commit is picked up by the next run of this
pull request; a re-run of an old run uses the description it had then.

## Security

Only `owner/repo#number` that passed a strict pattern is used, as separate
arguments and never through `eval`. Git access is anonymous, the job's token is
not used, and there is no `pull_request_target`. A dependency's scripts run in
the build container only, never on the runner, and as the same user as this
repository's own build.

## Limits

* Dependencies of a dependency are not followed: list them all, in order.
* Only public repositories can be named.
* `ci/sync.sh` is sourced by the build action of `audioreach-workflows`, and
  the runner needs `jq` for it; the build container needs `git` and access to
  github.com.
* `ci/files_to_copy.sh` copies everything that is in `build/` into the image
  except headers, `.pc` files, `.la` files and static libraries.
* The dependency's `ci/build.sh` is run as it is. Whatever it installs outside
  `build/` and the SDK is lost with the container.
* The path with a `Depends-on` line has not yet run on a Yocto SDK.
