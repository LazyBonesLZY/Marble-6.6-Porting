This fixture runs the old/new actual FQ private functions in an artificial,
local tree. It does not create sockets, interact with traffic or change any
queue configuration. Start with `net/sched/sch_fq.c` from the pin specified in
the coverage note before the FQ adaptation. Copy prepare.py and check_fq.c
to a fresh temporary folder, run prepare.py with the exact source path, then:
```sh
for variant in 0 1; do
    gcc -std=gnu11 -O2 -Wall -Wextra -Werror -fno-pie -no-pie \
        -fsanitize=address,undefined -DNEW="$variant" check_fq.c -o "fq-test-$variant"
    ASAN_OPTIONS=detect_leaks=0:abort_on_error=1 "./fq-test-$variant"
done
```
LeakSanitizer is not used in the container; the fixture explicitly tears down
all its objects. This is not a throughput, latency or real-network test.
