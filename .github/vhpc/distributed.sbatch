#!/usr/bin/env bash
#SBATCH --nodes=2
#SBATCH --ntasks-per-node=4
#SBATCH --time=00:05:00
#SBATCH --output=/shared/slurm.log
set -euo pipefail

export PATH="/shared/runtime/bin:$PATH"
srun --mpi=pmix --nodes=2 --ntasks=2 --ntasks-per-node=1 build/tests/miaow_distributed_runtime

# PRRTE spreads ranks across both nodes and uses the remaining slots for children.
coupling=/shared/build/examples/10_model_coupling
cd examples/10_model_coupling
for ranks in 2 3; do
    prterun --prtemca ras slurm --map-by node --bind-to none -n "$ranks" \
        "$coupling/miaow_distributed_model_coupling" \
        "$coupling/regression-output/miaow_example_10_model_coupling"
done
