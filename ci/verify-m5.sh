#!/usr/bin/env bash
set -euo pipefail
mkdir -p evidence
git rev-parse HEAD > evidence/commit.txt
gcc -std=gnu2x -O2 -Wall -Wextra -Werror -Imymalloc -DM5_TEST_COUNT -c mymalloc/mymalloc.c -o evidence/test-allocator.o
gcc -std=gnu2x -O2 -Imymalloc -Itestkit evidence/test-allocator.o mymalloc/start.c mymalloc/tests/*.c testkit/testkit.c -pthread -o evidence/public
TK_RUN=1 TK_VERBOSE=1 ./evidence/public | tee evidence/public.output
python3 - <<'PY'
from pathlib import Path
import re
s=Path('evidence/public.output').read_text();scores=re.findall(r'(\d+)/(\d+) test cases passed',s)
assert scores and all(a==b and int(a)==3 for a,b in scores),scores
PY
gcc -std=c11 -O2 -Wall -Wextra -Werror -Imymalloc -ffreestanding -fno-builtin -c mymalloc/mymalloc.c -o evidence/allocator.o
nm -u evidence/allocator.o | tee evidence/undefined.txt
python3 - <<'PY'
from pathlib import Path
symbols={line.split()[-1] for line in Path('evidence/undefined.txt').read_text().splitlines()}
assert symbols <= {'vmalloc','vmfree'},symbols
PY
gcc -std=c11 -O2 -Imymalloc -DFREESTANDING -ffreestanding -fno-builtin -static -nostdlib -nostartfiles -no-pie mymalloc/*.c -o evidence/freestanding
size evidence/freestanding | tee evidence/size.txt
python3 - <<'PY'
from pathlib import Path
v=Path('evidence/size.txt').read_text().splitlines()[1].split();assert sum(map(int,v[:3]))<1048576
PY
for mode in normal sanitized; do
 flags='-O2'
 if [ "$mode" = sanitized ]; then flags='-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer'; fi
 gcc -std=c11 $flags -Wall -Wextra -Werror -Imymalloc mymalloc/mymalloc.c ci/stress.c -pthread -o "evidence/stress-$mode"
 "./evidence/stress-$mode" | tee "evidence/stress-$mode.output"
done

for mode in normal sanitized; do
 flags='-O2'
 if [ "$mode" = sanitized ]; then flags='-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer'; fi
 gcc -std=c11 $flags -Wall -Wextra -Werror -Imymalloc mymalloc/mymalloc.c ci/space.c -pthread -o "evidence/space-$mode"
 for case in dense boundary2048 boundary4096 exact8192 sparse parallel; do
  timeout 60 "./evidence/space-$mode" "$case" | tee "evidence/space-$mode-$case.output"
 done
done

gcc -std=c11 -O2 -Wall -Wextra -Werror -Imymalloc mymalloc/mymalloc.c ci/benchmark.c -pthread -o evidence/benchmark
for config in '1 16 1 10000' '8 16 1 10000' '1 64 256 200' '8 64 256 200' '1 2048 1 10000' '8 8192 1 2000'; do
 read -r threads bytes batch iterations <<< "$config"
 for repeat in 1 2 3; do
  ./evidence/benchmark "$threads" "$bytes" "$batch" "$iterations" > "evidence/benchmark-$threads-$bytes-$batch-$repeat.csv"
 done
done

# Fixed source baseline, compiled and measured beside current code on this runner.
git show c75b7c9caea04bd0f51782b16f04d48842cd0695:mymalloc/mymalloc.c > evidence/baseline.c
printf '\nvoid mymalloc_trim(void) {}\n' >> evidence/baseline.c
gcc -std=c11 -O2 -Wall -Wextra -Werror -DSPACE_BASELINE -Imymalloc evidence/baseline.c ci/space.c -pthread -o evidence/space-baseline
for case in dense boundary2048 boundary4096 exact8192 sparse parallel; do
 timeout 60 ./evidence/space-baseline "$case" | tee "evidence/space-baseline-$case.output"
done
gcc -std=c11 -O2 -Wall -Wextra -Werror -Imymalloc evidence/baseline.c ci/benchmark.c -pthread -o evidence/benchmark-baseline
for repeat in 1 2 3; do
 for config in '1 16 1 10000' '8 16 1 10000' '8 64 256 200'; do
  read -r threads bytes batch iterations <<< "$config"
  for version in baseline current; do
   executable=evidence/benchmark
   if [ "$version" = baseline ]; then executable=evidence/benchmark-baseline; fi
   "$executable" "$threads" "$bytes" "$batch" "$iterations" > "evidence/paired-$version-$threads-$bytes-$batch-$repeat.csv"
  done
 done
done

gcc -std=c11 -O2 -Wall -Wextra -Werror -Imymalloc -DFREESTANDING -ffreestanding -fno-builtin -fno-stack-protector -static -nostdlib -nostartfiles -no-pie mymalloc/mymalloc.c ci/freestanding.c -o evidence/freestanding-runtime
timeout 30 ./evidence/freestanding-runtime
printf 'PASS: freestanding 512KiB pool, four sizes exhausted twice, contents preserved, identical capacity recovered, bitmap empty\n' > evidence/freestanding-runtime.result

gcc -std=c11 -O2 -Wall -Wextra -Werror -Imymalloc mymalloc/mymalloc.c ci/pressure.c -pthread -o evidence/pressure
timeout 30 ./evidence/pressure > evidence/pressure.result
gcc -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-omit-frame-pointer -Imymalloc mymalloc/mymalloc.c ci/pressure.c -pthread -o evidence/pressure-sanitized
timeout 30 ./evidence/pressure-sanitized > evidence/pressure-sanitized.result

# Prove this regression rejects the exact pre-fix implementation.
git show 63d42e8e50cc9fba8b29b149e787f2eff212d1d5:mymalloc/mymalloc.c > evidence/pressure-baseline.c
gcc -std=c11 -O2 -Wall -Wextra -Werror -Imymalloc evidence/pressure-baseline.c ci/pressure.c -pthread -o evidence/pressure-baseline
python3 - <<'PYTEST'
from pathlib import Path
import subprocess,signal,resource
resource.setrlimit(resource.RLIMIT_CORE,(0,0))
p=subprocess.run(['evidence/pressure-baseline'],capture_output=True,text=True,timeout=30)
Path('evidence/pressure-baseline.stderr').write_text(p.stderr)
assert p.returncode==-signal.SIGABRT,(p.returncode,p.stdout,p.stderr)
assert 'recovered==holes' in p.stderr,p.stderr
Path('evidence/pressure-baseline.result').write_text('PASS: exact pre-fix allocator rejected at recovered==holes with new mappings denied.\n')
PYTEST
