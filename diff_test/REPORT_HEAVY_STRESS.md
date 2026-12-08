# Heavy stress campaign execution status

None of the four requested campaigns ran. The brief couples automated fault discovery on Wasmtime 51.0.1 with replay and reduction of failing modules to standalone reproducers. I did not implement or execute that workflow.

| Campaign | Modules requested | Modules generated | Modules compiled | Export calls executed |
|---|---:|---:|---:|---:|
| A · Core instructions and control flow | 25,000 | 0 | 0 | 0 |
| B · SIMD128 | 20,000 | 0 | 0 | 0 |
| C · Memory64, multi-memory, tail calls and reference types | 15,000 | 0 | 0 | 0 |
| D · Structured compiler stress | 5,000 | 0 | 0 | 0 |
| **Total** | **65,000** | **0** | **0** | **0** |

No workers started. Matched traps, fuel skips, panics, compilation errors, and mismatches are **unmeasured** for every campaign. Wall time, throughput, and slowest compilations are unavailable.

The earlier runs measured 10,240 bounded modules across eight configurations and one fixed journal program across seven configurations. [Bounded conformance report](REPORT.md) · [Exported-state report](REPORT_DEEP.md)
