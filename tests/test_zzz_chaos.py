"""Random faults under a random workload, checked by an oracle (chaos.py).

    CHAOS_SECONDS   how long faults are injected per round (default 45; 75 on
                    the cluster bed - a node restart takes a while)
    CHAOS_ROUNDS    rounds, each with a fresh set and its own check (default 1)
    CHAOS_SEED      repeat a run (the seed is printed and part of every failure)

Named zzz_ so it runs last - it restarts everything.
"""

import os
import random

import pytest

from chaos import run_chaos
from conftest import CLUSTER_NODES

SECONDS = float(os.environ.get("CHAOS_SECONDS") or (75 if CLUSTER_NODES else 45))
ROUNDS = int(os.environ.get("CHAOS_ROUNDS") or 1)
SEED = int(os.environ.get("CHAOS_SEED") or 0) or random.SystemRandom().randrange(1, 2 ** 31)


@pytest.mark.slow
def test_random_faults_converge(docker_client, set_name):
    for r in range(ROUNDS):
        seed = SEED + r
        print(f"\nchaos round {r + 1}/{ROUNDS}: seed {seed}, {SECONDS:.0f} s of faults "
              f"(repeat with CHAOS_SEED={seed} CHAOS_SECONDS={SECONDS:.0f})")
        try:
            run_chaos(docker_client, f"{set_name}_{r}", seed, SECONDS)
        except AssertionError as e:
            raise AssertionError(f"chaos seed {seed}: {e}") from None
