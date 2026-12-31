# Mutation-testing campaign (section 10)

Every mutant is one textual change at a reviewed decision point of the
allocator or its experiments; the mutant's killing test runs against the
mutated build. KILLED = the suite detected the defect (a mutant the
compiler rejects counts as killed by the build). SURVIVED = a coverage
gap, worth a test before it is worth an argument.

| mutant | injected defect | verdict | killed by |
| --- | --- | --- | --- |
| M01 | off-by-one size-class rounding | KILLED | fast_alloc_tests --gtest_filter=SizeClassTest.*:AlignedTest.*:ApiTest.* (crash, exit -11) |
| M02 | R01 skipped batch contribution | KILLED | fast_alloc_experiment_tests --gtest_filter=R01Test.* (failed, exit 1) |
| M03 | R01 byte budget drift | KILLED | fast_alloc_experiment_tests --gtest_filter=R01Test.* (failed, exit 1) |
| M04 | R02 transfer slot count drift | KILLED | fast_alloc_experiment_tests --gtest_filter=R02Test.* (crash, exit -11) |
| M05 | R12 quarantine bytes doubled | KILLED | fast_alloc_experiment_tests --gtest_filter=QuarantineTest.* (failed, exit 1) |
| M06 | R05 decay fraction halved | KILLED | fast_alloc_experiment_tests --gtest_filter=R05Test.* (failed, exit 1) |
| M07 | R10 run detection disabled | KILLED | fast_alloc_experiment_tests --gtest_filter=R10Test.* (failed, exit 1) |
| M08 | R01 publish batch limit off by one | KILLED | fast_alloc_experiment_tests --gtest_filter=R01Test.* (failed, exit 1) |
| M09 | R01B group link corruption | KILLED | fast_alloc_experiment_tests --gtest_filter=R01BTest.* (failed, exit 1) |
| M10 | R03 shard selection skewed | KILLED | fast_alloc_experiment_tests --gtest_filter=R03Test.* (failed, exit 1) |
| M11 | page-bin pop count drift | KILLED | fast_alloc_experiment_tests --gtest_filter=R03Test.* (failed, exit 1) |
| M12 | R04 retired-cache pool cap drift | KILLED | fast_alloc_tests --gtest_filter=ConcurrencyTest.PoolLimit* (failed, exit 1) |

**Kill score: 100.0%** (12 killed, 0 survived, 0 misconfigured, 12 mutants).

What each defect is: M01 blocks land one class too small: every class-boundary and alignment test must notice; M02 the pending byte accounting loses one block per batch: the byte-exact tests must notice; M03 the pressure drain never fires: a queue may sit past its byte budget; M04 the transfer cache skips slots and reaches its bound half as fast; M05 the quarantine fills twice as fast: the eviction point of the byte-limit test moves; M06 the half-interval sweep releases half as much: the exact byte assertions fail; M07 no spans ever merge: the one-call-per-run assertions of R10 fail; M08 every published batch carries one block less: the push-count arithmetic of the R01 test fails; M09 every group's second block is linked at its head: run chains corrupt; M10 the shard hash collapses: back-to-back spans land on one shard; M11 a popped bin undercounts by one: the per-shard and total span assertions fail; M12 the retired-cache pool parks twice as many caches: the 31/32/33 boundary test fails

Reproduce:

```bash
python3 scripts/mutation/run_mutation.py             # the whole campaign
python3 scripts/mutation/run_mutation.py --only M02  # one mutant
```
