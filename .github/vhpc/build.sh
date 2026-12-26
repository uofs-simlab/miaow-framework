#!/usr/bin/env bash
set -euo pipefail

# Build the launcher and its PMIx client at the same path on both workers.
prefix=/shared/runtime
export PATH="$prefix/bin:/opt/venv/bin:$PATH"
export PKG_CONFIG_PATH="$prefix/lib/pkgconfig"

build_release() {
    local project=$1 archive=$2 checksum=$3
    shift 3
    curl -fsSLO "https://github.com/openpmix/$project/releases/download/v${archive#*-}/$archive.tar.bz2"
    echo "$checksum  $archive.tar.bz2" | sha256sum --check
    tar -xjf "$archive.tar.bz2"

    # Build the Slurm component into PRRTE because PMIx cannot load plug-ins.
    (
        cd "$archive"
        ./configure --prefix="$prefix" --disable-static --disable-dlopen "$@"
        make -j4 install
    )
}

if [[ ! -d "$prefix" ]]; then
    # srun uses the PMIx server supplied by Rocky Linux.
    build_release openpmix "pmix-$MIAOW_PMIX_VERSION" "$MIAOW_PMIX_SHA256" \
        --enable-legacy-servers
    build_release prrte prrte-5.0.0rc3 \
        08ae026793fa3730a9fd00a3666acbdca348f09b8e4813dc642d1603f68717c8 \
        --with-pmix="$prefix" --with-slurm
fi

cmake -S . -B build -DMIAOW_USE_PMIX=ON -DBUILD_TESTING=ON
cmake --build build --parallel 4 --target miaow_distributed_runtime miaow_distributed_model_coupling

# Generate the checked single-process reference before submitting the Slurm job.
ctest --test-dir build -R '^miaow_example_10_model_coupling$' --no-tests=error --output-on-failure
