#!/bin/bash
# 
# Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
# SPDX-License-Identifier: BSD-3-Clause
#
set -ex

PREBUILD_SCRIPT_PATH="${PREBUILD_SCRIPT:-$(dirname "${BASH_SOURCE[0]}")/pre_build.sh}"
source "$PREBUILD_SCRIPT_PATH"

# load build args from file if environment variable is not set
if [ -z "${BUILD_ARGS}" ]; then
    BUILD_OPTIONS_FILE="${GITHUB_WORKSPACE}/ci/build_options.txt"
    BUILD_ARGS="$(sed -E 's/#.*$//' "$BUILD_OPTIONS_FILE" | sed '/^[[:space:]]*$/d' | tr '\n' ' ')"
fi

echo "Running build script..."
# Build/Compile audioreach-pipewire
source ${GITHUB_WORKSPACE}/install/environment-setup-armv8-2a-qcom-linux

# Build the pull requests named by "Depends-on:" (listed in depends-on.txt by
# ci/sync.sh, see ci/DEPENDS_ON.md) with their own ci/build.sh. What they
# install is copied into the SDK, so that this repository is configured
# against it, and into build/, so that it reaches the image with this one.
if [ -s "${GITHUB_WORKSPACE}/depends-on.txt" ]; then
    mkdir -p "${GITHUB_WORKSPACE}/build"
    while read -r ref; do
        repo="${ref%#*}"
        pr="${ref#*#}"
        dep="${GITHUB_WORKSPACE}/depends-on/${repo//\//-}-${pr}"
        rm -rf "${dep}"
        git init -q "${dep}"
        GIT_TERMINAL_PROMPT=0 git -C "${dep}" fetch -q --depth=1 "https://github.com/${repo}.git" "refs/pull/${pr}/head" ||
            { echo "::error title=Depends-on::cannot fetch ${ref}"; exit 1; }
        git -C "${dep}" checkout -q FETCH_HEAD
        echo "Depends-on: ${ref} at $(git -C "${dep}" rev-parse HEAD)"

        # Its build starts from a clean environment and finds the SDK installed here.
        ln -s "${GITHUB_WORKSPACE}/install" "${dep}/install"
        env -i PATH="${PATH}" HOME="${HOME:-/}" GITHUB_WORKSPACE="${dep}" bash "${dep}/ci/build.sh" ||
            { echo "::error title=Depends-on::building ${ref} failed"; exit 1; }

        for dst in "${SDKTARGETSYSROOT}" "${GITHUB_WORKSPACE}/build"; do
            tar -C "${dep}/build" -cf - . | tar -C "${dst}" --keep-directory-symlink --no-overwrite-dir -xf -
        done
    done < "${GITHUB_WORKSPACE}/depends-on.txt"
    rm -rf "${GITHUB_WORKSPACE}/depends-on"
fi

# make sure we are in the right directory
cd ${GITHUB_WORKSPACE}


# Run autoreconf to generate the configure script
autoreconf -Wcross --verbose --install --force --exclude=autopoint
autoconf --force

# Run the configure script with the specified arguments
./configure ${BUILD_ARGS}

# make
make DESTDIR=${GITHUB_WORKSPACE}/build install
