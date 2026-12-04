# Local benchmark baseline

Historical pre-WAL measurements. Rerun the benchmark for current performance;
these results exclude the new WAL and durable commit costs.

Host: macOS-26.5-arm64-arm-64bit-Mach-O (arm64). Seed 42; 3 runs per case.
Numbers below are medians across runs. Raw per-run percentiles and counters are in samples.jsonl.

| Records | Frames | Order | Insert ops/s | Keyed reads/s | Update ops/s | Delete ops/s | Scan calls/s | Insert checkpoint ms | File bytes after insert |
| --- | --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 10,000 | 16 | sequential | 276,198 | 1,151,260 | 2,070,630 | 275,214 | 947,830 | 0.023 | 974,848 |
| 10,000 | 16 | shuffled | 223,460 | 342,527 | 319,904 | 125,187 | 445,815 | 0.025 | 913,408 |
| 10,000 | 256 | sequential | 268,292 | 1,080,580 | 2,073,150 | 274,114 | 974,778 | 0.235 | 974,848 |
| 10,000 | 256 | shuffled | 275,123 | 919,107 | 1,592,230 | 262,669 | 840,954 | 0.223 | 913,408 |
| 100,000 | 16 | sequential | 152,927 | 851,034 | 1,961,100 | 157,912 | 729,772 | 0.068 | 9,670,656 |
| 100,000 | 16 | shuffled | 111,219 | 240,299 | 291,513 | 79,970 | 284,104 | 0.060 | 8,953,856 |
| 100,000 | 256 | sequential | 145,090 | 773,216 | 1,808,890 | 142,992 | 705,011 | 0.346 | 9,670,656 |
| 100,000 | 256 | shuffled | 135,203 | 274,127 | 320,501 | 93,497 | 353,040 | 0.377 | 8,953,856 |

These are instrumented single-threaded prototype measurements, not durable transaction rates.
Each phase starts with an empty application cache; the OS cache is uncontrolled and often warm.
Verification, payload generation, percentile sorting, and reopening are outside measured intervals.
Operation timing includes API result storage, clock calls, and instrumentation overhead.
Scans return up to 64 entries per call; their rates are not individual-record throughput.
Checkpoint is measured separately and flushes streams, not fsync. No cross-engine comparison is implied.
Record pages remain allocated after deletion, so file size does not measure live payload alone.
