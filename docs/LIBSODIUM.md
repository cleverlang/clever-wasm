# libsodium: native C, cleverWASM AOT-C, JIT, V8 and Wasmtime

`src/aot_c.clvr` validates a Wasm module and turns it into one C11 file. This page records how
fast that C runs on libsodium's own test programs, next to native C, cleverWASM's JIT, V8 and
Wasmtime, and how to use the emitted C.

Time of AOT-C (guard mode, the recommended build) relative to each engine, geometric mean over the 97
tests that can be timed. Below 1.0x, AOT-C is faster. In brackets: tests where it is faster / level
within 2% / slower.

| AOT-C compared with | Zen 5 | M5 Max | Zen 5, wide + SIMD | M5 Max, wide + SIMD |
|---|---:|---:|---:|---:|
| V8 | **0.908x** (76 / 9 / 12) | **0.948x** (81 / 13 / 3) | n/a | n/a |
| Wasmtime | **0.820x** (97 / 0 / 0) | **0.880x** (88 / 4 / 5) | **0.824x** (84 / 8 / 5) | **0.913x** (82 / 10 / 5) |
| cleverWASM JIT | **0.857x** (94 / 3 / 0) | **0.772x** (93 / 3 / 1) | n/a | n/a |
| Native C | **1.562x** (18 / 6 / 73) | **1.820x** (4 / 6 / 87) | **1.267x** (22 / 10 / 65) | **1.527x** (17 / 9 / 71) |
| Native C, no SLP | **1.651x** (13 / 7 / 77) | **1.839x** (3 / 7 / 87) | **1.335x** (19 / 15 / 63) | **1.544x** (14 / 9 / 74) |

AOT-C is the fastest of the Wasm engines here on average, on both machines, but it does not win every
test and it is **not** near native speed overall. Two things explain most of the distance to native C:

- **The portable build has no 64x64 to 128-bit multiply**, so curve arithmetic needs more
  instructions. With wide-arithmetic, X25519 goes from 1.93x native to 0.94x on Zen 5 and from about
  1.9x to 0.96x on M5 Max, and Ed25519 ends within 10% of native on both.
- **Native libsodium has hand-written AES, SHA-2, Salsa20 and AVX-512 code** that a Wasm build does not
  include. AEGIS, `ipcrypt`, SHA-2, SLH-DSA, long XSalsa20 streams (`stream`, `stream2`) and, on
  Zen 5, Argon2 are 2 to 19 times slower than native on every Wasm engine.

## Are the answers right?

libsodium's benchmark build (`-DBENCHMARKS`) turns `printf` into nothing. It checks return codes,
not the bytes that were computed, so a fast wrong answer would go unnoticed. Every test is
therefore built a second time (`-DBROWSER_TESTS`), and everything it prints is compared byte for
byte with libsodium's reference file `test/default/<name>.exp`.

| Engine | `lime1`, exact output | `wide`, exact output |
|---|---:|---:|
| Native C, and native without SLP | 106 / 106 | 106 / 106 |
| AOT-C: guard, relaxed traps (`lime1` only), checked | 103 / 106 | 103 / 106 |
| cleverWASM JIT | 103 / 106 | 103 / 106 (interpreted) |
| V8 (Node v26.15.0) | 103 / 106 | not supported |
| Wasmtime 48.0.11 | 103 / 106 | 103 / 106 |

Both machines give the same counts. The same three tests fail on every Wasm engine:

| Test | Why |
|---|---|
| `sodium_utils2`, `sodium_utils4` | They test `sodium_malloc`'s guard pages. Wasm has no `mprotect`, so the programs abort. |
| `sodium_utils3` | Same subject. All but the last line is right; that line is lost because the program leaves through `_exit` while Wasm libc still buffers it. |

**Why not "96/96"?** The suite is often called the "96-test" suite, here and in the README, but
libsodium at this commit has 106 test programs. The 106 split like this:

- 103 give exact output on every engine, and 3 fail on every Wasm engine (above);
- of the 103, 97 are in the speed tables. The other six do less than 100 µs of work:
  `aead_aes256gcm` and `aead_aes256gcm2` return at once, because libsodium has no AES-GCM without AES
  instructions, and `misuse`, `onetimeauth2`, `sodium_core` and `sodium_version` hardly compute anything.

## Results: AMD EPYC Zen 5

AMD EPYC 9B45, 8 threads of a shared cloud machine, Linux 7.2.9, clang 23.1.7, pinned to one CPU. Fastest of 10 runs. 2026-12-16.

### By primitive

Geometric mean of time relative to native C.

| Primitive | tests | Native C, no SLP | AOT-C | AOT-C relaxed traps | AOT-C checked | cleverWASM JIT | V8 | Wasmtime |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| Ed25519 | 6 | 0.99x | 1.85x | 1.89x | 2.31x | 2.05x | 1.96x | 2.02x |
| Ristretto255 | 3 | 1.00x | 1.93x | 2.01x | 2.44x | 2.14x | 2.07x | 2.12x |
| X25519 | 7 | 1.00x | 1.93x | 1.92x | 2.17x | 2.06x | 1.88x | 2.04x |
| box (X25519 + XSalsa20-Poly1305) | 8 | 0.99x | 1.78x | 1.77x | 2.01x | 1.91x | 1.74x | 1.89x |
| ChaCha20 | 2 | 1.00x | 0.99x | 0.95x | 1.20x | 1.15x | 1.04x | 1.11x |
| Poly1305 | 2 | 1.01x | 1.13x | 1.26x | 1.40x | 1.53x | 1.50x | 1.58x |
| AEAD: ChaCha20-Poly1305 | 4 | 0.95x | 1.12x | 1.10x | 1.40x | 1.45x | 1.33x | 1.52x |
| AEAD: AEGIS | 2 | 1.00x | 6.53x | 6.76x | 9.23x | 8.55x | 9.26x | 8.80x |
| BLAKE2b | 4 | 0.99x | 0.98x | 0.97x | 1.17x | 1.23x | 1.16x | 1.23x |
| SHA-2, HMAC, HKDF | 12 | 0.98x | 2.25x | 2.31x | 3.04x | 2.53x | 2.62x | 2.54x |
| SHA-3, SHAKE, TurboSHAKE | 8 | 1.02x | 1.25x | 1.33x | 1.50x | 1.83x | 1.36x | 2.17x |
| Argon2 | 3 | 1.00x | 3.97x | 3.80x | 4.33x | 4.00x | 3.95x | 4.68x |
| scrypt | 2 | 1.00x | 0.85x | 0.83x | 0.97x | 0.90x | 0.90x | 0.91x |
| ML-KEM, X-Wing | 3 | 1.01x | 1.91x | 1.83x | 2.46x | 2.36x | 2.04x | 2.51x |
| ML-DSA | 1 | 0.99x | 1.85x | 1.62x | 3.22x | 2.38x | 2.06x | 2.70x |
| SLH-DSA | 1 | 0.96x | 3.70x | 3.71x | 4.60x | 3.94x | 3.99x | 3.96x |

### AOT-C against each engine

| Against | geomean time ratio | faster | tie | slower |
|---|---:|---:|---:|---:|
| Native C | 1.562x | 18 | 6 | 73 |
| Native C, no SLP | 1.651x | 13 | 7 | 77 |
| AOT-C relaxed traps | 1.000x | 18 | 57 | 22 |
| AOT-C checked | 0.824x | 97 | 0 | 0 |
| cleverWASM JIT | 0.857x | 94 | 3 | 0 |
| V8 | 0.908x | 76 | 9 | 12 |
| Wasmtime | 0.820x | 97 | 0 | 0 |

### Every test

Time per iteration: native C in µs, every other engine as a multiple of native C.

| Test | Native C (µs) | Native C, no SLP | AOT-C | AOT-C relaxed traps | AOT-C checked | cleverWASM JIT | V8 | Wasmtime |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| `aead_aegis128l` | 59.1 | 1.00x | 6.96x | 6.98x | 9.71x | 8.91x | 9.54x | 9.25x |
| `aead_aegis256` | 68.2 | 1.00x | 6.14x | 6.55x | 8.77x | 8.20x | 8.99x | 8.38x |
| `aead_chacha20poly1305` | 44.1 | 1.00x | 1.12x | 1.10x | 1.45x | 1.45x | 1.41x | 1.58x |
| `aead_chacha20poly13052` | 116 | 1.00x | 1.18x | 1.16x | 1.35x | 1.63x | 1.36x | 1.67x |
| `aead_xchacha20poly1305` | 53.9 | 0.83x | 0.96x | 0.94x | 1.23x | 1.20x | 1.17x | 1.30x |
| `auth` | 8.86 | 0.98x | 2.07x | 2.13x | 2.86x | 2.38x | 2.48x | 2.34x |
| `auth2` | 0.197 | 0.97x | 4.11x | 4.29x | 5.27x | 4.25x | 4.46x | 4.47x |
| `auth3` | 0.405 | 0.97x | 4.01x | 4.20x | 5.08x | 4.29x | 4.52x | 4.55x |
| `auth5` | 7.07e+03 | 0.99x | 1.50x | 1.52x | 2.04x | 1.73x | 1.78x | 1.70x |
| `auth6` | 0.821 | 1.01x | 1.83x | 1.89x | 2.53x | 2.07x | 2.17x | 2.08x |
| `auth7` | 3.47e+03 | 0.99x | 1.56x | 1.59x | 2.15x | 1.86x | 1.90x | 1.82x |
| `box` | 109 | 1.00x | 1.10x | 1.09x | 1.19x | 1.16x | 1.06x | 1.15x |
| `box2` | 110 | 1.00x | 1.10x | 1.09x | 1.19x | 1.16x | 1.06x | 1.15x |
| `box7` | 5.51e+04 | 0.99x | 2.15x | 2.14x | 2.40x | 2.27x | 2.07x | 2.24x |
| `box8` | 1.62e+05 | 1.00x | 2.18x | 2.17x | 2.43x | 2.29x | 2.10x | 2.27x |
| `box_easy` | 110 | 1.00x | 2.18x | 2.17x | 2.36x | 2.29x | 2.10x | 2.27x |
| `box_easy2` | 6.76e+03 | 0.94x | 1.94x | 1.93x | 2.28x | 2.19x | 1.91x | 2.14x |
| `box_seal` | 302 | 1.00x | 2.11x | 2.09x | 2.42x | 2.25x | 2.07x | 2.24x |
| `box_seed` | 9.1 | 1.02x | 2.02x | 2.00x | 2.51x | 2.25x | 2.09x | 2.26x |
| `chacha20` | 448 | 1.00x | 0.73x | 0.67x | 0.96x | 0.93x | 0.83x | 0.88x |
| `codecs` | 746 | 1.04x | 0.91x | 0.89x | 1.11x | 1.01x | 1.02x | 1.08x |
| `codecs2` | 0.0624 | 0.92x | 0.82x | 0.86x | 1.11x | 1.01x | 0.90x | 1.57x |
| `codecs3` | 0.166 | 1.03x | 1.10x | 1.01x | 1.28x | 1.26x | 1.24x | 1.84x |
| `core1` | 0.069 | 1.00x | 0.98x | 0.95x | 1.00x | 1.06x | 1.02x | 1.14x |
| `core2` | 0.0666 | 1.00x | 1.02x | 0.98x | 1.12x | 1.09x | 1.07x | 1.10x |
| `core3` | 3.63e+04 | 0.44x | 1.15x | 1.16x | 1.42x | 1.21x | 1.22x | 1.22x |
| `core4` | 0.192 | 0.36x | 0.36x | 0.35x | 0.38x | 0.41x | 0.39x | 0.40x |
| `core5` | 0.0666 | 1.00x | 1.02x | 0.98x | 1.12x | 1.09x | 1.07x | 1.10x |
| `core6` | 0.192 | 0.36x | 0.36x | 0.35x | 0.39x | 0.41x | 0.39x | 0.40x |
| `core_ed25519` | 1.39e+05 | 0.99x | 1.84x | 1.92x | 2.28x | 2.07x | 1.97x | 2.04x |
| `core_ed25519_h2c` | 310 | 0.99x | 1.60x | 1.62x | 1.86x | 1.76x | 1.67x | 1.74x |
| `core_keccak1600` | 2.17 | 0.98x | 1.45x | 1.29x | 1.60x | 1.91x | 1.45x | 2.34x |
| `core_ristretto255` | 2.54e+05 | 1.00x | 2.00x | 2.10x | 2.59x | 2.23x | 2.17x | 2.21x |
| `core_ristretto255_h2c` | 94.6 | 1.00x | 1.72x | 1.76x | 2.07x | 1.87x | 1.80x | 1.86x |
| `ed25519_convert` | 1.55e+04 | 1.01x | 1.86x | 1.87x | 2.26x | 2.04x | 1.91x | 2.04x |
| `generichash` | 284 | 1.00x | 1.05x | 1.04x | 1.18x | 1.51x | 1.24x | 1.42x |
| `generichash2` | 23.7 | 1.00x | 0.83x | 0.82x | 1.01x | 1.04x | 0.99x | 1.03x |
| `generichash3` | 22.8 | 1.00x | 0.86x | 0.85x | 1.04x | 1.04x | 1.03x | 1.03x |
| `hash` | 373 | 0.98x | 3.38x | 3.48x | 4.48x | 3.66x | 3.56x | 3.71x |
| `hash3` | 0.207 | 0.98x | 1.70x | 1.70x | 2.36x | 2.02x | 2.06x | 1.96x |
| `hash_sha3256` | 8.79 | 1.06x | 1.25x | 1.27x | 1.66x | 2.03x | 1.40x | 2.32x |
| `hash_sha3512` | 9.12 | 0.98x | 1.22x | 1.22x | 1.59x | 1.95x | 1.35x | 2.24x |
| `ipcrypt` | 1.06e+03 | 1.00x | 14.90x | 15.04x | 18.48x | 18.34x | 18.12x | 19.04x |
| `kdf` | 11 | 0.98x | 1.24x | 1.19x | 1.51x | 1.39x | 1.41x | 1.50x |
| `kdf_hkdf` | 174 | 0.98x | 2.56x | 2.66x | 3.41x | 2.77x | 2.97x | 2.86x |
| `kdf_hkdf2` | 9.22 | 0.99x | 2.19x | 2.26x | 2.98x | 2.46x | 2.59x | 2.52x |
| `kdf_hkdf3` | 3.15 | 0.99x | 1.63x | 1.65x | 2.24x | 1.90x | 1.97x | 1.88x |
| `kdf_hkdf4` | 7.81 | 0.98x | 2.17x | 2.25x | 2.99x | 2.43x | 2.51x | 2.45x |
| `kem` | 335 | 1.01x | 1.96x | 1.90x | 2.47x | 2.34x | 2.05x | 2.47x |
| `kem_mlkem768` | 366 | 1.01x | 1.80x | 1.68x | 2.42x | 2.38x | 2.00x | 2.59x |
| `kem_xwing` | 827 | 1.00x | 1.98x | 1.91x | 2.49x | 2.36x | 2.06x | 2.47x |
| `keygen` | 7.16 | 1.00x | 0.68x | 0.59x | 0.88x | 0.85x | 0.83x | 0.91x |
| `kx` | 373 | 1.00x | 1.85x | 1.84x | 2.09x | 1.96x | 1.80x | 1.94x |
| `metamorphic` | 8.07e+03 | 1.00x | 1.40x | 1.40x | 1.83x | 1.65x | 1.65x | 1.64x |
| `onetimeauth` | 0.206 | 1.02x | 1.02x | 1.29x | 1.28x | 1.52x | 1.57x | 1.49x |
| `onetimeauth7` | 1.54e+03 | 0.99x | 1.27x | 1.23x | 1.53x | 1.53x | 1.43x | 1.68x |
| `pqsign_mldsa44` | 5.95e+03 | 0.99x | 1.85x | 1.62x | 3.22x | 2.38x | 2.06x | 2.70x |
| `pqsign_slhdsa_sha2128s` | 4.5e+05 | 0.96x | 3.70x | 3.71x | 4.60x | 3.94x | 3.99x | 3.96x |
| `pwhash_argon2i` | 5.26e+04 | 1.00x | 3.83x | 3.69x | 4.21x | 3.88x | 3.82x | 4.53x |
| `pwhash_argon2id` | 5.99e+04 | 1.00x | 3.87x | 3.69x | 4.19x | 3.86x | 3.82x | 4.54x |
| `pwhash_argon2id2` | 6.52e+03 | 1.00x | 4.23x | 4.05x | 4.60x | 4.27x | 4.22x | 4.98x |
| `pwhash_scrypt` | 7.96e+05 | 1.00x | 0.86x | 0.83x | 0.97x | 0.90x | 0.90x | 0.90x |
| `pwhash_scrypt_ll` | 5.24e+04 | 1.00x | 0.85x | 0.83x | 0.98x | 0.91x | 0.90x | 0.91x |
| `randombytes` | 853 | 1.00x | 1.57x | 1.58x | 2.13x | 2.24x | 2.33x | 2.41x |
| `scalarmult` | 126 | 1.00x | 1.71x | 1.69x | 1.94x | 1.81x | 1.66x | 1.79x |
| `scalarmult2` | 8.87 | 1.02x | 2.03x | 2.01x | 2.52x | 2.25x | 2.09x | 2.25x |
| `scalarmult5` | 26.9 | 1.00x | 2.20x | 2.20x | 2.38x | 2.32x | 2.12x | 2.30x |
| `scalarmult6` | 26.9 | 1.00x | 2.20x | 2.19x | 2.45x | 2.32x | 2.12x | 2.28x |
| `scalarmult7` | 53.9 | 1.00x | 2.20x | 2.19x | 2.37x | 2.31x | 2.11x | 2.29x |
| `scalarmult8` | 2.39e+03 | 1.00x | 1.48x | 1.47x | 1.60x | 1.56x | 1.43x | 1.55x |
| `scalarmult_ed25519` | 454 | 0.99x | 2.01x | 2.10x | 3.07x | 2.26x | 2.16x | 2.21x |
| `scalarmult_ristretto255` | 735 | 0.99x | 2.07x | 2.18x | 2.72x | 2.36x | 2.27x | 2.32x |
| `secretbox` | 1.1 | 0.99x | 0.89x | 0.91x | 1.02x | 0.95x | 0.97x | 1.11x |
| `secretbox2` | 0.752 | 0.97x | 0.91x | 0.90x | 1.04x | 0.99x | 1.00x | 1.13x |
| `secretbox7` | 2.79e+03 | 1.00x | 1.38x | 1.36x | 1.66x | 1.57x | 1.48x | 1.66x |
| `secretbox8` | 5.58e+03 | 0.98x | 1.22x | 1.20x | 1.43x | 1.39x | 1.34x | 1.57x |
| `secretbox_easy` | 4.14 | 0.99x | 1.10x | 1.10x | 1.30x | 1.23x | 1.21x | 1.35x |
| `secretbox_easy2` | 4.08e+03 | 0.98x | 1.72x | 1.77x | 2.14x | 1.90x | 1.89x | 2.32x |
| `secretstream_xchacha20poly1305` | 30.1 | 0.98x | 1.24x | 1.21x | 1.60x | 1.56x | 1.40x | 1.56x |
| `shorthash` | 0.899 | 1.00x | 1.01x | 1.02x | 1.05x | 1.18x | 1.04x | 1.14x |
| `sign` | 1.01e+05 | 1.00x | 1.93x | 1.93x | 2.33x | 2.13x | 2.08x | 2.07x |
| `sign2` | 177 | 0.99x | 1.91x | 1.92x | 2.24x | 2.11x | 2.02x | 2.04x |
| `siphashx24` | 1.17 | 1.00x | 1.01x | 1.01x | 1.05x | 1.07x | 1.08x | 1.08x |
| `sodium_utils` | 9.42e+03 | 0.94x | 1.01x | 0.89x | 1.17x | 1.55x | 1.47x | 1.50x |
| `stream` | 5.32e+03 | 1.00x | 5.80x | 5.81x | 6.99x | 6.32x | 6.11x | 6.14x |
| `stream2` | 4.72e+03 | 1.00x | 5.56x | 5.58x | 6.65x | 5.82x | 5.83x | 5.82x |
| `stream3` | 0.213 | 0.93x | 0.84x | 0.83x | 0.96x | 0.88x | 0.88x | 0.92x |
| `stream4` | 0.473 | 0.96x | 0.84x | 0.85x | 0.95x | 0.88x | 0.85x | 0.96x |
| `stream5` | 50.6 | 0.40x | 0.82x | 0.83x | 0.98x | 0.88x | 0.83x | 0.94x |
| `stream6` | 2.7 | 0.37x | 0.57x | 0.57x | 0.69x | 0.60x | 0.58x | 0.67x |
| `verify1` | 1.22e+04 | 1.00x | 1.52x | 1.32x | 1.99x | 2.79x | 2.87x | 2.95x |
| `xchacha20` | 2.92e+03 | 0.99x | 1.33x | 1.33x | 1.51x | 1.42x | 1.32x | 1.39x |
| `xof2` | 2.45 | 1.12x | 1.30x | 1.31x | 1.61x | 1.95x | 1.42x | 2.38x |
| `xof_shake128` | 9.95 | 1.00x | 1.22x | 1.25x | 1.60x | 1.98x | 1.35x | 2.27x |
| `xof_shake256` | 9.74 | 1.07x | 1.26x | 2.25x | 1.64x | 2.03x | 1.38x | 2.32x |
| `xof_turboshake128` | 3.66 | 1.01x | 1.16x | 1.16x | 1.22x | 1.50x | 1.30x | 1.80x |
| `xof_turboshake256` | 3.69 | 1.00x | 1.17x | 1.16x | 1.21x | 1.43x | 1.28x | 1.81x |
| **geomean vs native** | 1.00x | **0.946x** | **1.562x** | **1.562x** | **1.896x** | **1.823x** | **1.720x** | **1.906x** |

## Results: Apple M5 Max

Apple M5 Max, 18 cores, macOS 27.3, Apple clang 21.0.0, not pinned. Fastest of 14 runs. 2026-12-16.

### By primitive

Geometric mean of time relative to native C.

| Primitive | tests | Native C, no SLP | AOT-C | AOT-C relaxed traps | AOT-C checked | cleverWASM JIT | V8 | Wasmtime |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| Ed25519 | 6 | 1.00x | 1.78x | 1.78x | 2.09x | 1.99x | 1.90x | 2.08x |
| Ristretto255 | 3 | 1.00x | 1.85x | 1.84x | 2.19x | 2.06x | 1.95x | 2.09x |
| X25519 | 7 | 1.00x | 1.89x | 1.87x | 2.18x | 2.18x | 2.06x | 2.36x |
| box (X25519 + XSalsa20-Poly1305) | 8 | 1.00x | 1.88x | 1.84x | 2.18x | 2.16x | 2.04x | 2.32x |
| ChaCha20 | 2 | 1.00x | 1.51x | 1.45x | 1.75x | 1.67x | 1.60x | 1.78x |
| Poly1305 | 2 | 0.98x | 1.56x | 1.54x | 1.67x | 1.84x | 1.60x | 2.00x |
| AEAD: ChaCha20-Poly1305 | 4 | 0.98x | 1.48x | 1.44x | 1.95x | 1.68x | 1.58x | 1.70x |
| AEAD: AEGIS | 2 | 1.00x | 4.78x | 4.52x | 9.10x | 7.53x | 5.70x | 5.78x |
| BLAKE2b | 4 | 1.00x | 1.55x | 1.56x | 1.63x | 3.26x | 1.61x | 1.64x |
| SHA-2, HMAC, HKDF | 12 | 0.95x | 4.15x | 4.09x | 5.28x | 4.48x | 4.22x | 4.11x |
| SHA-3, SHAKE, TurboSHAKE | 8 | 0.99x | 1.13x | 1.11x | 1.68x | 2.62x | 1.21x | 1.36x |
| Argon2 | 3 | 0.99x | 1.34x | 1.35x | 1.68x | 5.32x | 1.46x | 1.45x |
| scrypt | 2 | 0.90x | 0.92x | 0.93x | 1.19x | 1.15x | 0.93x | 0.96x |
| ML-KEM, X-Wing | 3 | 1.00x | 1.70x | 1.62x | 2.37x | 2.51x | 1.88x | 2.09x |
| ML-DSA | 1 | 1.00x | 1.35x | 1.22x | 2.38x | 2.19x | 1.53x | 1.70x |
| SLH-DSA | 1 | 1.00x | 7.66x | 7.53x | 8.80x | 8.01x | 7.96x | 8.12x |

### AOT-C against each engine

| Against | geomean time ratio | faster | tie | slower |
|---|---:|---:|---:|---:|
| Native C | 1.820x | 4 | 6 | 87 |
| Native C, no SLP | 1.839x | 3 | 7 | 87 |
| AOT-C relaxed traps | 1.023x | 4 | 65 | 28 |
| AOT-C checked | 0.822x | 87 | 8 | 2 |
| cleverWASM JIT | 0.772x | 93 | 3 | 1 |
| V8 | 0.948x | 81 | 13 | 3 |
| Wasmtime | 0.880x | 88 | 4 | 5 |

### Every test

Time per iteration: native C in µs, every other engine as a multiple of native C.

| Test | Native C (µs) | Native C, no SLP | AOT-C | AOT-C relaxed traps | AOT-C checked | cleverWASM JIT | V8 | Wasmtime |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| `aead_aegis128l` | 52.9 | 1.00x | 4.74x | 4.46x | 8.85x | 7.36x | 5.70x | 5.75x |
| `aead_aegis256` | 57 | 1.01x | 4.81x | 4.58x | 9.36x | 7.70x | 5.71x | 5.80x |
| `aead_chacha20poly1305` | 30 | 0.92x | 1.49x | 1.40x | 2.86x | 1.75x | 1.62x | 1.73x |
| `aead_chacha20poly13052` | 76.6 | 1.00x | 1.45x | 1.43x | 1.75x | 1.55x | 1.47x | 1.67x |
| `aead_xchacha20poly1305` | 31.2 | 1.00x | 1.43x | 1.39x | 1.67x | 1.69x | 1.59x | 1.69x |
| `auth` | 3.64 | 0.97x | 4.14x | 4.08x | 4.98x | 4.33x | 4.18x | 3.95x |
| `auth2` | 0.0844 | 0.87x | 6.85x | 6.79x | 8.32x | 7.25x | 7.19x | 7.16x |
| `auth3` | 0.194 | 0.87x | 6.02x | 5.90x | 7.22x | 6.49x | 6.32x | 6.32x |
| `auth5` | 2.97e+03 | 1.01x | 2.81x | 2.75x | 3.78x | 2.99x | 2.88x | 2.85x |
| `auth6` | 0.335 | 0.97x | 3.95x | 3.91x | 4.85x | 4.44x | 4.18x | 3.52x |
| `auth7` | 1.57e+03 | 0.96x | 2.79x | 2.65x | 3.41x | 2.94x | 2.82x | 2.82x |
| `box` | 35.6 | 1.00x | 1.85x | 1.82x | 2.03x | 2.15x | 2.03x | 2.29x |
| `box2` | 35.9 | 1.00x | 1.85x | 1.82x | 2.03x | 2.14x | 2.01x | 2.27x |
| `box7` | 3.56e+04 | 1.00x | 1.84x | 1.82x | 2.12x | 2.13x | 2.01x | 2.27x |
| `box8` | 1.04e+05 | 1.00x | 1.86x | 1.84x | 2.16x | 2.17x | 2.03x | 2.31x |
| `box_easy` | 70.7 | 1.00x | 1.85x | 1.82x | 2.07x | 2.14x | 2.01x | 2.29x |
| `box_easy2` | 4.2e+03 | 0.98x | 1.83x | 1.69x | 2.18x | 2.00x | 1.94x | 2.12x |
| `box_seal` | 188 | 1.00x | 1.89x | 1.86x | 2.24x | 2.17x | 2.04x | 2.34x |
| `box_seed` | 5 | 1.01x | 2.11x | 2.11x | 2.72x | 2.38x | 2.29x | 2.70x |
| `chacha20` | 230 | 1.01x | 1.25x | 1.16x | 1.42x | 1.31x | 1.28x | 1.40x |
| `codecs` | 405 | 1.04x | 1.13x | 1.07x | 1.38x | 1.30x | 1.21x | 1.32x |
| `codecs2` | 0.0356 | 0.94x | 1.81x | 1.76x | 2.11x | 1.56x | 1.31x | 2.20x |
| `codecs3` | 0.126 | 1.00x | 1.52x | 1.49x | 1.79x | 1.54x | 1.15x | 1.91x |
| `core1` | 0.0574 | 1.00x | 0.99x | 0.98x | 0.99x | 1.02x | 1.00x | 1.05x |
| `core2` | 0.0568 | 1.00x | 1.00x | 1.00x | 1.00x | 1.02x | 1.02x | 1.05x |
| `core3` | 1.13e+04 | 1.00x | 2.71x | 2.70x | 3.15x | 2.85x | 2.82x | 2.89x |
| `core4` | 0.058 | 1.00x | 1.00x | 0.98x | 1.00x | 1.06x | 1.02x | 1.09x |
| `core5` | 0.0566 | 1.00x | 0.96x | 1.00x | 0.94x | 1.03x | 1.02x | 0.99x |
| `core6` | 0.0544 | 1.00x | 0.99x | 1.01x | 0.99x | 1.12x | 1.09x | 1.16x |
| `core_ed25519` | 8.82e+04 | 1.00x | 1.72x | 1.71x | 2.02x | 1.96x | 1.83x | 1.97x |
| `core_ed25519_h2c` | 227 | 1.00x | 1.48x | 1.48x | 1.60x | 1.61x | 1.56x | 1.62x |
| `core_keccak1600` | 0.955 | 0.99x | 1.21x | 1.19x | 1.97x | 3.22x | 1.30x | 1.51x |
| `core_ristretto255` | 1.53e+05 | 1.00x | 1.88x | 1.87x | 2.28x | 2.16x | 2.00x | 2.18x |
| `core_ristretto255_h2c` | 68.5 | 0.99x | 1.61x | 1.61x | 1.75x | 1.68x | 1.67x | 1.69x |
| `ed25519_convert` | 9.83e+03 | 1.01x | 1.78x | 1.78x | 2.12x | 1.94x | 1.89x | 2.12x |
| `generichash` | 179 | 1.01x | 1.42x | 1.44x | 1.48x | 2.20x | 1.47x | 1.56x |
| `generichash2` | 13.7 | 1.00x | 1.42x | 1.48x | 1.42x | 3.44x | 1.52x | 1.51x |
| `generichash3` | 13.1 | 1.00x | 1.47x | 1.50x | 1.46x | 3.54x | 1.52x | 1.53x |
| `hash` | 221 | 0.99x | 4.01x | 3.97x | 5.48x | 4.54x | 4.26x | 4.63x |
| `hash3` | 0.0882 | 0.94x | 3.80x | 3.69x | 4.31x | 4.47x | 3.49x | 3.34x |
| `hash_sha3256` | 3.78 | 0.98x | 1.17x | 1.17x | 2.05x | 2.83x | 1.27x | 1.41x |
| `hash_sha3512` | 3.79 | 0.99x | 1.18x | 1.17x | 2.05x | 2.89x | 1.27x | 1.41x |
| `ipcrypt` | 932 | 1.00x | 10.67x | 11.60x | 15.33x | 13.51x | 11.75x | 11.85x |
| `kdf` | 6.34 | 1.00x | 1.95x | 1.89x | 2.29x | 4.20x | 1.99x | 2.03x |
| `kdf_hkdf` | 71.5 | 0.95x | 5.07x | 5.05x | 6.93x | 5.37x | 5.23x | 4.87x |
| `kdf_hkdf2` | 3.78 | 0.98x | 4.18x | 4.19x | 6.12x | 4.49x | 4.19x | 4.19x |
| `kdf_hkdf3` | 1.25 | 0.97x | 3.32x | 3.30x | 4.28x | 3.54x | 3.31x | 3.33x |
| `kdf_hkdf4` | 3.06 | 0.97x | 4.60x | 4.57x | 5.81x | 4.82x | 4.58x | 4.32x |
| `kem` | 195 | 0.99x | 1.76x | 1.69x | 2.37x | 2.44x | 1.93x | 2.16x |
| `kem_mlkem768` | 206 | 1.00x | 1.59x | 1.48x | 2.33x | 2.60x | 1.78x | 1.94x |
| `kem_xwing` | 482 | 1.00x | 1.76x | 1.71x | 2.41x | 2.49x | 1.95x | 2.19x |
| `keygen` | 3.36 | 1.01x | 1.24x | 1.09x | 1.42x | 1.43x | 1.41x | 1.61x |
| `kx` | 202 | 1.00x | 1.88x | 1.86x | 2.20x | 2.19x | 2.05x | 2.34x |
| `metamorphic` | 4.12e+03 | 0.99x | 2.14x | 2.09x | 2.72x | 2.59x | 2.26x | 2.30x |
| `onetimeauth` | 0.109 | 0.98x | 1.46x | 1.46x | 1.56x | 1.69x | 1.45x | 1.97x |
| `onetimeauth7` | 1.01e+03 | 0.99x | 1.68x | 1.62x | 1.79x | 2.02x | 1.76x | 2.03x |
| `pqsign_mldsa44` | 4.26e+03 | 1.00x | 1.35x | 1.22x | 2.38x | 2.19x | 1.53x | 1.70x |
| `pqsign_slhdsa_sha2128s` | 1.6e+05 | 1.00x | 7.66x | 7.53x | 8.80x | 8.01x | 7.96x | 8.12x |
| `pwhash_argon2i` | 1.1e+05 | 0.98x | 1.32x | 1.33x | 1.65x | 5.10x | 1.41x | 1.42x |
| `pwhash_argon2id` | 1.2e+05 | 0.99x | 1.34x | 1.35x | 1.69x | 5.19x | 1.48x | 1.47x |
| `pwhash_argon2id2` | 1.37e+04 | 1.00x | 1.35x | 1.36x | 1.69x | 5.70x | 1.50x | 1.47x |
| `pwhash_scrypt` | 5.68e+05 | 0.90x | 0.92x | 0.93x | 1.20x | 1.15x | 0.94x | 0.97x |
| `pwhash_scrypt_ll` | 3.94e+04 | 0.90x | 0.92x | 0.92x | 1.17x | 1.14x | 0.92x | 0.96x |
| `randombytes` | 769 | 1.01x | 1.42x | 1.49x | 2.92x | 2.50x | 1.83x | 1.96x |
| `scalarmult` | 61.9 | 1.00x | 1.89x | 1.87x | 2.21x | 2.19x | 2.06x | 2.36x |
| `scalarmult2` | 4.92 | 1.01x | 2.07x | 2.08x | 2.67x | 2.33x | 2.26x | 2.68x |
| `scalarmult5` | 17.4 | 1.00x | 1.85x | 1.83x | 2.03x | 2.15x | 2.02x | 2.30x |
| `scalarmult6` | 17.4 | 1.00x | 1.85x | 1.83x | 2.12x | 2.15x | 2.02x | 2.30x |
| `scalarmult7` | 34.7 | 1.00x | 1.85x | 1.83x | 2.07x | 2.16x | 2.01x | 2.30x |
| `scalarmult8` | 1.06e+03 | 1.00x | 1.83x | 1.80x | 2.00x | 2.13x | 2.00x | 2.27x |
| `scalarmult_ed25519` | 265 | 1.00x | 1.93x | 1.93x | 2.37x | 2.23x | 2.06x | 2.27x |
| `scalarmult_ristretto255` | 404 | 1.00x | 2.08x | 2.07x | 2.64x | 2.43x | 2.23x | 2.49x |
| `secretbox` | 0.658 | 0.98x | 1.15x | 1.15x | 1.30x | 1.39x | 1.21x | 1.31x |
| `secretbox2` | 0.451 | 0.99x | 1.22x | 1.18x | 1.29x | 1.33x | 1.25x | 1.34x |
| `secretbox7` | 2.12e+03 | 0.99x | 1.47x | 1.44x | 1.60x | 1.64x | 1.50x | 1.61x |
| `secretbox8` | 3.75e+03 | 0.99x | 1.55x | 1.51x | 1.62x | 1.71x | 1.58x | 1.76x |
| `secretbox_easy` | 2.76 | 1.00x | 1.32x | 1.30x | 1.46x | 1.58x | 1.36x | 1.44x |
| `secretbox_easy2` | 2.18e+03 | 1.09x | 3.03x | 2.80x | 3.05x | 3.24x | 3.10x | 3.80x |
| `secretstream_xchacha20poly1305` | 20.6 | 0.99x | 1.56x | 1.53x | 1.74x | 1.71x | 1.62x | 1.74x |
| `shorthash` | 0.729 | 1.00x | 0.98x | 0.98x | 1.00x | 1.05x | 1.04x | 1.09x |
| `sign` | 5.43e+04 | 1.00x | 2.00x | 2.00x | 2.42x | 2.23x | 2.17x | 2.42x |
| `sign2` | 104 | 0.99x | 1.84x | 1.84x | 2.13x | 2.02x | 1.97x | 2.17x |
| `siphashx24` | 1 | 1.00x | 0.98x | 0.98x | 1.01x | 1.03x | 1.04x | 1.06x |
| `sodium_utils` | 1e+04 | 1.00x | 0.99x | 0.89x | 1.01x | 1.24x | 1.13x | 1.19x |
| `stream` | 7e+03 | 1.00x | 3.33x | 3.33x | 3.73x | 3.70x | 3.46x | 3.47x |
| `stream2` | 4.92e+03 | 1.00x | 3.91x | 3.90x | 4.45x | 4.13x | 4.07x | 4.10x |
| `stream3` | 0.129 | 1.00x | 1.18x | 1.19x | 1.28x | 1.20x | 1.21x | 1.21x |
| `stream4` | 0.251 | 1.00x | 1.23x | 1.23x | 1.34x | 1.29x | 1.24x | 1.28x |
| `stream5` | 16 | 1.00x | 1.85x | 1.84x | 2.44x | 2.06x | 1.90x | 1.94x |
| `stream6` | 0.789 | 1.00x | 1.43x | 1.42x | 2.00x | 1.73x | 1.45x | 1.55x |
| `verify1` | 1.82e+04 | 1.00x | 1.29x | 0.60x | 0.96x | 1.28x | 1.32x | 1.36x |
| `xchacha20` | 1.16e+03 | 1.00x | 1.84x | 1.81x | 2.15x | 2.12x | 2.00x | 2.28x |
| `xof2` | 1.23 | 0.99x | 1.04x | 1.03x | 1.61x | 2.25x | 1.14x | 1.28x |
| `xof_shake128` | 4.2 | 0.99x | 1.12x | 1.10x | 1.93x | 2.86x | 1.20x | 1.35x |
| `xof_shake256` | 4.25 | 0.98x | 1.10x | 1.08x | 1.90x | 2.81x | 1.18x | 1.33x |
| `xof_turboshake128` | 2.24 | 1.00x | 1.11x | 1.09x | 1.14x | 2.17x | 1.18x | 1.32x |
| `xof_turboshake256` | 2.24 | 1.00x | 1.11x | 1.09x | 1.13x | 2.15x | 1.17x | 1.32x |
| **geomean vs native** | 1.00x | **0.990x** | **1.820x** | **1.779x** | **2.213x** | **2.356x** | **1.919x** | **2.069x** |

## With wide-arithmetic and simd128

The same tests built with `-Dcpu=lime1+simd128+wide_arithmetic`. V8 in Node 26.15 does not support
wide-arithmetic. cleverWASM's JIT at `d7fdb46` refuses these modules (status 24) and runs them in its interpreter,
roughly 100 to 200 times slower than AOT-C, so neither has a column.

### AMD EPYC Zen 5

| Primitive | tests | Native C, no SLP | AOT-C | AOT-C checked | Wasmtime |
|---|---:|---:|---:|---:|---:|
| Ed25519 | 6 | 1.00x | 1.01x | 1.18x | 1.08x |
| Ristretto255 | 3 | 1.01x | 1.04x | 1.27x | 1.11x |
| X25519 | 7 | 1.00x | 0.94x | 1.04x | 0.94x |
| box (X25519 + XSalsa20-Poly1305) | 8 | 1.02x | 0.89x | 1.00x | 0.90x |
| ChaCha20 | 2 | 1.00x | 0.77x | 0.84x | 0.83x |
| Poly1305 | 2 | 0.98x | 1.32x | 1.53x | 1.59x |
| AEAD: ChaCha20-Poly1305 | 4 | 0.95x | 1.25x | 1.44x | 1.59x |
| AEAD: AEGIS | 2 | 1.00x | 5.52x | 7.97x | 7.76x |
| BLAKE2b | 4 | 0.99x | 0.95x | 1.15x | 1.20x |
| SHA-2, HMAC, HKDF | 12 | 0.98x | 2.10x | 2.81x | 2.38x |
| SHA-3, SHAKE, TurboSHAKE | 8 | 1.02x | 1.22x | 1.48x | 2.17x |
| Argon2 | 3 | 1.00x | 2.60x | 2.79x | 4.63x |
| scrypt | 2 | 1.00x | 0.79x | 0.84x | 0.85x |
| ML-KEM, X-Wing | 3 | 1.01x | 1.24x | 1.54x | 1.76x |
| ML-DSA | 1 | 0.98x | 1.27x | 1.95x | 2.13x |
| SLH-DSA | 1 | 0.96x | 3.68x | 4.71x | 3.89x |

| Against | geomean time ratio | faster | tie | slower |
|---|---:|---:|---:|---:|
| Native C | 1.267x | 22 | 10 | 65 |
| Native C, no SLP | 1.335x | 19 | 15 | 63 |
| AOT-C checked | 0.850x | 97 | 0 | 0 |
| Wasmtime | 0.824x | 84 | 8 | 5 |

<details><summary>Every test, AMD EPYC Zen 5</summary>

Time per iteration: native C in µs, every other engine as a multiple of native C.

| Test | Native C (µs) | Native C, no SLP | AOT-C | AOT-C checked | Wasmtime |
|---|---:|---:|---:|---:|---:|
| `aead_aegis128l` | 59.7 | 0.99x | 5.52x | 7.93x | 7.89x |
| `aead_aegis256` | 68.2 | 1.00x | 5.51x | 8.00x | 7.64x |
| `aead_chacha20poly1305` | 44.9 | 1.00x | 1.26x | 1.50x | 1.64x |
| `aead_chacha20poly13052` | 117 | 0.99x | 1.25x | 1.38x | 1.70x |
| `aead_xchacha20poly1305` | 54.2 | 0.84x | 1.03x | 1.22x | 1.31x |
| `auth` | 8.93 | 0.99x | 1.94x | 2.68x | 2.18x |
| `auth2` | 0.198 | 0.96x | 3.72x | 4.69x | 4.02x |
| `auth3` | 0.404 | 0.98x | 3.67x | 4.68x | 4.12x |
| `auth5` | 7.05e+03 | 0.99x | 1.46x | 1.94x | 1.66x |
| `auth6` | 0.821 | 0.98x | 1.69x | 2.34x | 1.93x |
| `auth7` | 3.51e+03 | 0.98x | 1.48x | 2.00x | 1.72x |
| `box` | 109 | 1.00x | 0.52x | 0.57x | 0.52x |
| `box2` | 110 | 1.00x | 0.53x | 0.56x | 0.52x |
| `box7` | 5.48e+04 | 1.00x | 1.07x | 1.16x | 1.04x |
| `box8` | 1.63e+05 | 1.00x | 1.06x | 1.14x | 1.03x |
| `box_easy` | 110 | 1.00x | 1.05x | 1.12x | 1.02x |
| `box_easy2` | 5.94e+03 | 1.11x | 1.10x | 1.28x | 1.22x |
| `box_seal` | 304 | 1.00x | 1.07x | 1.20x | 1.07x |
| `box_seed` | 9.17 | 1.02x | 1.04x | 1.36x | 1.13x |
| `chacha20` | 449 | 1.00x | 0.90x | 0.99x | 1.07x |
| `codecs` | 744 | 1.04x | 0.97x | 1.13x | 1.15x |
| `codecs2` | 0.0586 | 1.05x | 0.99x | 1.10x | 1.70x |
| `codecs3` | 0.162 | 1.02x | 1.12x | 1.30x | 2.06x |
| `core1` | 0.069 | 1.00x | 0.97x | 1.03x | 1.14x |
| `core2` | 0.0666 | 1.00x | 1.00x | 1.08x | 1.10x |
| `core3` | 3.65e+04 | 0.44x | 1.17x | 1.46x | 1.22x |
| `core4` | 0.192 | 0.36x | 0.36x | 0.37x | 0.40x |
| `core5` | 0.0666 | 1.00x | 1.00x | 1.08x | 1.10x |
| `core6` | 0.193 | 0.36x | 0.36x | 0.39x | 0.40x |
| `core_ed25519` | 1.42e+05 | 0.99x | 0.99x | 1.15x | 1.05x |
| `core_ed25519_h2c` | 310 | 1.00x | 1.04x | 1.11x | 1.14x |
| `core_keccak1600` | 2.17 | 0.98x | 1.20x | 1.46x | 2.18x |
| `core_ristretto255` | 2.54e+05 | 0.99x | 1.01x | 1.28x | 1.06x |
| `core_ristretto255_h2c` | 94.7 | 1.00x | 1.09x | 1.19x | 1.22x |
| `ed25519_convert` | 1.55e+04 | 1.01x | 1.02x | 1.19x | 1.10x |
| `generichash` | 283 | 1.00x | 1.05x | 1.23x | 1.42x |
| `generichash2` | 23.7 | 0.99x | 0.83x | 1.00x | 1.01x |
| `generichash3` | 22.8 | 1.00x | 0.86x | 1.04x | 1.03x |
| `hash` | 373 | 0.99x | 3.18x | 4.13x | 3.51x |
| `hash3` | 0.207 | 0.98x | 1.69x | 2.35x | 1.94x |
| `hash_sha3256` | 8.8 | 1.07x | 1.27x | 1.65x | 2.34x |
| `hash_sha3512` | 9.17 | 0.98x | 1.23x | 1.59x | 2.24x |
| `ipcrypt` | 1.07e+03 | 1.00x | 14.12x | 15.42x | 16.82x |
| `kdf` | 11 | 0.98x | 1.09x | 1.36x | 1.40x |
| `kdf_hkdf` | 174 | 1.00x | 2.37x | 3.09x | 2.63x |
| `kdf_hkdf2` | 9.42 | 0.98x | 1.99x | 2.69x | 2.27x |
| `kdf_hkdf3` | 3.15 | 0.99x | 1.55x | 2.09x | 1.81x |
| `kdf_hkdf4` | 7.89 | 0.98x | 1.95x | 2.71x | 2.25x |
| `kem` | 335 | 1.03x | 1.21x | 1.48x | 1.63x |
| `kem_mlkem768` | 370 | 1.00x | 1.32x | 1.69x | 2.09x |
| `kem_xwing` | 839 | 0.99x | 1.19x | 1.46x | 1.61x |
| `keygen` | 7.19 | 0.99x | 0.81x | 0.93x | 0.99x |
| `kx` | 373 | 1.00x | 0.90x | 0.99x | 0.89x |
| `metamorphic` | 8.08e+03 | 1.00x | 1.42x | 1.79x | 1.63x |
| `onetimeauth` | 0.167 | 0.97x | 1.21x | 1.46x | 1.50x |
| `onetimeauth7` | 1.53e+03 | 0.99x | 1.45x | 1.60x | 1.69x |
| `pqsign_mldsa44` | 5.96e+03 | 0.98x | 1.27x | 1.95x | 2.13x |
| `pqsign_slhdsa_sha2128s` | 4.5e+05 | 0.96x | 3.68x | 4.71x | 3.89x |
| `pwhash_argon2i` | 5.26e+04 | 1.01x | 2.53x | 2.74x | 4.48x |
| `pwhash_argon2id` | 5.97e+04 | 1.00x | 2.53x | 2.72x | 4.48x |
| `pwhash_argon2id2` | 6.51e+03 | 1.00x | 2.73x | 2.90x | 4.95x |
| `pwhash_scrypt` | 7.97e+05 | 1.00x | 0.78x | 0.83x | 0.84x |
| `pwhash_scrypt_ll` | 5.28e+04 | 1.00x | 0.81x | 0.86x | 0.87x |
| `randombytes` | 855 | 1.00x | 1.90x | 2.30x | 2.82x |
| `scalarmult` | 126 | 1.00x | 0.82x | 0.91x | 0.81x |
| `scalarmult2` | 8.9 | 1.02x | 1.03x | 1.30x | 1.09x |
| `scalarmult5` | 26.9 | 1.00x | 1.07x | 1.14x | 1.03x |
| `scalarmult6` | 27 | 1.00x | 1.06x | 1.14x | 1.05x |
| `scalarmult7` | 54 | 1.00x | 1.07x | 1.12x | 1.08x |
| `scalarmult8` | 2.4e+03 | 1.00x | 0.71x | 0.77x | 0.70x |
| `scalarmult_ed25519` | 453 | 0.99x | 1.00x | 1.28x | 1.06x |
| `scalarmult_ristretto255` | 736 | 1.03x | 1.01x | 1.33x | 1.06x |
| `secretbox` | 1.11 | 0.98x | 0.83x | 0.92x | 0.99x |
| `secretbox2` | 0.755 | 0.98x | 0.81x | 0.89x | 0.98x |
| `secretbox7` | 2.8e+03 | 1.00x | 1.37x | 1.47x | 1.51x |
| `secretbox8` | 5.59e+03 | 0.98x | 1.22x | 1.35x | 1.41x |
| `secretbox_easy` | 4.15 | 0.99x | 1.07x | 1.27x | 1.28x |
| `secretbox_easy2` | 3.97e+03 | 0.97x | 1.84x | 1.93x | 1.95x |
| `secretstream_xchacha20poly1305` | 30 | 0.98x | 1.52x | 1.70x | 1.77x |
| `shorthash` | 0.9 | 1.00x | 1.00x | 1.04x | 1.15x |
| `sign` | 1.01e+05 | 1.00x | 1.02x | 1.22x | 1.09x |
| `sign2` | 177 | 0.99x | 0.99x | 1.13x | 1.07x |
| `siphashx24` | 1.17 | 1.00x | 1.01x | 1.04x | 1.08x |
| `sodium_utils` | 9.38e+03 | 0.93x | 1.11x | 1.21x | 1.62x |
| `stream` | 5.34e+03 | 1.00x | 6.15x | 7.36x | 6.44x |
| `stream2` | 4.73e+03 | 1.00x | 5.57x | 6.66x | 5.71x |
| `stream3` | 0.213 | 0.97x | 0.81x | 0.91x | 0.87x |
| `stream4` | 0.462 | 0.99x | 0.72x | 0.78x | 0.79x |
| `stream5` | 50.7 | 0.40x | 0.71x | 0.81x | 0.78x |
| `stream6` | 2.71 | 0.37x | 0.49x | 0.57x | 0.58x |
| `verify1` | 1.27e+04 | 0.97x | 1.59x | 1.90x | 2.91x |
| `xchacha20` | 2.93e+03 | 0.99x | 0.65x | 0.71x | 0.65x |
| `xof2` | 2.49 | 1.12x | 1.30x | 1.60x | 2.32x |
| `xof_shake128` | 10.1 | 0.99x | 1.22x | 1.60x | 2.26x |
| `xof_shake256` | 9.83 | 1.07x | 1.26x | 1.65x | 2.32x |
| `xof_turboshake128` | 3.75 | 1.00x | 1.14x | 1.18x | 1.91x |
| `xof_turboshake256` | 3.76 | 0.99x | 1.13x | 1.18x | 1.84x |
| **geomean vs native** | 1.00x | **0.948x** | **1.267x** | **1.489x** | **1.537x** |

</details>

### Apple M5 Max

| Primitive | tests | Native C, no SLP | AOT-C | AOT-C checked | Wasmtime |
|---|---:|---:|---:|---:|---:|
| Ed25519 | 6 | 1.00x | 1.07x | 1.18x | 1.14x |
| Ristretto255 | 3 | 1.00x | 1.09x | 1.21x | 1.15x |
| X25519 | 7 | 1.00x | 0.96x | 1.09x | 1.05x |
| box (X25519 + XSalsa20-Poly1305) | 8 | 1.00x | 0.98x | 1.08x | 1.05x |
| ChaCha20 | 2 | 1.00x | 1.30x | 1.38x | 1.36x |
| Poly1305 | 2 | 0.99x | 1.52x | 1.57x | 1.72x |
| AEAD: ChaCha20-Poly1305 | 4 | 0.97x | 1.74x | 2.16x | 1.83x |
| AEAD: AEGIS | 2 | 1.00x | 4.41x | 6.28x | 6.29x |
| BLAKE2b | 4 | 1.00x | 1.51x | 1.58x | 1.60x |
| SHA-2, HMAC, HKDF | 12 | 0.95x | 4.00x | 4.57x | 3.94x |
| SHA-3, SHAKE, TurboSHAKE | 8 | 0.99x | 1.10x | 1.64x | 1.34x |
| Argon2 | 3 | 0.98x | 0.99x | 1.15x | 1.30x |
| scrypt | 2 | 0.90x | 0.96x | 1.03x | 0.97x |
| ML-KEM, X-Wing | 3 | 0.99x | 1.14x | 1.64x | 1.33x |
| ML-DSA | 1 | 1.00x | 1.12x | 1.86x | 1.62x |
| SLH-DSA | 1 | 0.99x | 7.27x | 8.71x | 7.99x |

| Against | geomean time ratio | faster | tie | slower |
|---|---:|---:|---:|---:|
| Native C | 1.527x | 17 | 9 | 71 |
| Native C, no SLP | 1.544x | 14 | 9 | 74 |
| AOT-C checked | 0.865x | 82 | 11 | 4 |
| Wasmtime | 0.913x | 82 | 10 | 5 |

<details><summary>Every test, Apple M5 Max</summary>

Time per iteration: native C in µs, every other engine as a multiple of native C.

| Test | Native C (µs) | Native C, no SLP | AOT-C | AOT-C checked | Wasmtime |
|---|---:|---:|---:|---:|---:|
| `aead_aegis128l` | 52.9 | 1.00x | 4.27x | 6.15x | 6.21x |
| `aead_aegis256` | 56.6 | 1.01x | 4.56x | 6.42x | 6.38x |
| `aead_chacha20poly1305` | 29.9 | 0.92x | 1.79x | 3.06x | 1.84x |
| `aead_chacha20poly13052` | 76.8 | 1.00x | 1.57x | 1.84x | 1.74x |
| `aead_xchacha20poly1305` | 31.2 | 1.00x | 1.62x | 1.78x | 1.68x |
| `auth` | 3.65 | 0.97x | 3.94x | 4.36x | 3.75x |
| `auth2` | 0.0842 | 0.86x | 6.42x | 7.35x | 6.78x |
| `auth3` | 0.193 | 0.90x | 5.71x | 6.51x | 6.01x |
| `auth5` | 2.97e+03 | 1.01x | 2.85x | 3.31x | 2.85x |
| `auth6` | 0.335 | 0.97x | 3.78x | 4.00x | 3.35x |
| `auth7` | 1.59e+03 | 0.95x | 2.77x | 3.12x | 2.76x |
| `box` | 35.7 | 1.00x | 0.93x | 1.10x | 1.00x |
| `box2` | 35.9 | 1.00x | 0.93x | 1.10x | 1.00x |
| `box7` | 3.57e+04 | 1.00x | 0.95x | 1.01x | 1.02x |
| `box8` | 1.05e+05 | 1.00x | 0.94x | 0.99x | 1.01x |
| `box_easy` | 70.6 | 1.00x | 0.93x | 1.09x | 1.00x |
| `box_easy2` | 4.28e+03 | 1.02x | 0.97x | 0.92x | 0.95x |
| `box_seal` | 188 | 1.00x | 1.01x | 1.11x | 1.10x |
| `box_seed` | 4.98 | 1.01x | 1.18x | 1.41x | 1.38x |
| `chacha20` | 230 | 1.00x | 1.73x | 1.79x | 1.76x |
| `codecs` | 410 | 1.02x | 1.29x | 1.49x | 1.41x |
| `codecs2` | 0.0362 | 0.92x | 1.73x | 2.10x | 2.16x |
| `codecs3` | 0.126 | 1.00x | 1.51x | 1.75x | 1.74x |
| `core1` | 0.0576 | 1.00x | 0.99x | 0.99x | 1.05x |
| `core2` | 0.057 | 0.99x | 0.99x | 1.00x | 1.04x |
| `core3` | 1.13e+04 | 1.00x | 2.72x | 3.17x | 2.89x |
| `core4` | 0.058 | 1.00x | 1.00x | 1.00x | 1.10x |
| `core5` | 0.0566 | 1.00x | 1.00x | 1.00x | 1.05x |
| `core6` | 0.058 | 1.00x | 1.00x | 1.00x | 1.07x |
| `core_ed25519` | 8.9e+04 | 1.00x | 1.03x | 1.13x | 1.08x |
| `core_ed25519_h2c` | 227 | 1.00x | 1.09x | 1.14x | 1.12x |
| `core_keccak1600` | 0.959 | 0.99x | 1.05x | 1.65x | 1.31x |
| `core_ristretto255` | 1.53e+05 | 1.00x | 1.05x | 1.18x | 1.10x |
| `core_ristretto255_h2c` | 67.8 | 1.00x | 1.16x | 1.18x | 1.17x |
| `ed25519_convert` | 9.85e+03 | 1.00x | 1.08x | 1.20x | 1.19x |
| `generichash` | 179 | 0.99x | 1.41x | 1.48x | 1.53x |
| `generichash2` | 13.6 | 1.00x | 1.48x | 1.41x | 1.52x |
| `generichash3` | 13.1 | 1.00x | 1.49x | 1.45x | 1.53x |
| `hash` | 221 | 0.99x | 3.88x | 4.76x | 4.46x |
| `hash3` | 0.0882 | 0.94x | 3.67x | 3.78x | 3.30x |
| `hash_sha3256` | 3.76 | 0.99x | 1.18x | 2.05x | 1.41x |
| `hash_sha3512` | 3.75 | 0.99x | 1.19x | 2.05x | 1.41x |
| `ipcrypt` | 931 | 1.00x | 14.57x | 14.63x | 14.99x |
| `kdf` | 6.29 | 1.01x | 1.68x | 2.06x | 1.84x |
| `kdf_hkdf` | 71.2 | 0.95x | 4.78x | 5.86x | 4.57x |
| `kdf_hkdf2` | 3.79 | 0.97x | 3.98x | 4.99x | 3.95x |
| `kdf_hkdf3` | 1.24 | 0.98x | 3.31x | 3.85x | 3.26x |
| `kdf_hkdf4` | 3.05 | 0.97x | 4.38x | 4.77x | 4.07x |
| `kem` | 195 | 0.99x | 1.09x | 1.53x | 1.26x |
| `kem_mlkem768` | 207 | 0.99x | 1.23x | 1.87x | 1.46x |
| `kem_xwing` | 484 | 0.99x | 1.09x | 1.54x | 1.26x |
| `keygen` | 3.35 | 1.01x | 1.69x | 1.70x | 1.77x |
| `kx` | 201 | 1.00x | 0.96x | 1.04x | 1.04x |
| `metamorphic` | 4.13e+03 | 0.99x | 2.31x | 2.67x | 2.41x |
| `onetimeauth` | 0.108 | 0.99x | 1.22x | 1.29x | 1.48x |
| `onetimeauth7` | 1.01e+03 | 0.98x | 1.89x | 1.92x | 1.99x |
| `pqsign_mldsa44` | 4.26e+03 | 1.00x | 1.12x | 1.86x | 1.62x |
| `pqsign_slhdsa_sha2128s` | 1.59e+05 | 0.99x | 7.27x | 8.71x | 7.99x |
| `pwhash_argon2i` | 1.1e+05 | 0.98x | 1.00x | 1.17x | 1.32x |
| `pwhash_argon2id` | 1.24e+05 | 0.99x | 1.00x | 1.16x | 1.31x |
| `pwhash_argon2id2` | 1.56e+04 | 0.97x | 0.96x | 1.12x | 1.27x |
| `pwhash_scrypt` | 6.01e+05 | 0.90x | 0.96x | 1.03x | 0.97x |
| `pwhash_scrypt_ll` | 4.03e+04 | 0.90x | 0.95x | 1.02x | 0.96x |
| `randombytes` | 772 | 1.02x | 1.93x | 3.41x | 2.43x |
| `scalarmult` | 61.9 | 1.00x | 0.97x | 1.04x | 1.06x |
| `scalarmult2` | 4.94 | 1.00x | 1.13x | 1.34x | 1.32x |
| `scalarmult5` | 17.4 | 1.00x | 0.92x | 1.09x | 0.99x |
| `scalarmult6` | 17.4 | 1.00x | 0.92x | 0.98x | 0.99x |
| `scalarmult7` | 34.9 | 1.00x | 0.92x | 1.08x | 0.99x |
| `scalarmult8` | 1.06e+03 | 1.00x | 0.93x | 1.09x | 1.00x |
| `scalarmult_ed25519` | 264 | 1.00x | 1.06x | 1.23x | 1.13x |
| `scalarmult_ristretto255` | 410 | 1.00x | 1.08x | 1.28x | 1.19x |
| `secretbox` | 0.655 | 0.99x | 1.07x | 1.16x | 1.19x |
| `secretbox2` | 0.452 | 0.99x | 1.09x | 1.11x | 1.20x |
| `secretbox7` | 2.14e+03 | 0.99x | 1.51x | 1.56x | 1.60x |
| `secretbox8` | 3.79e+03 | 0.99x | 1.49x | 1.51x | 1.58x |
| `secretbox_easy` | 2.78 | 1.00x | 1.30x | 1.66x | 1.36x |
| `secretbox_easy2` | 2.32e+03 | 1.05x | 2.23x | 2.38x | 2.48x |
| `secretstream_xchacha20poly1305` | 20.7 | 0.99x | 2.03x | 2.17x | 2.10x |
| `shorthash` | 0.733 | 1.01x | 0.98x | 1.00x | 1.10x |
| `sign` | 5.45e+04 | 0.99x | 1.13x | 1.28x | 1.24x |
| `sign2` | 104 | 0.99x | 1.03x | 1.13x | 1.11x |
| `siphashx24` | 1.08 | 1.02x | 0.92x | 1.01x | 1.02x |
| `sodium_utils` | 9.74e+03 | 1.02x | 1.18x | 1.18x | 1.36x |
| `stream` | 7e+03 | 1.00x | 3.67x | 4.08x | 3.79x |
| `stream2` | 4.92e+03 | 1.00x | 3.92x | 4.47x | 4.08x |
| `stream3` | 0.13 | 1.00x | 1.15x | 1.21x | 1.18x |
| `stream4` | 0.251 | 1.00x | 1.08x | 1.11x | 1.12x |
| `stream5` | 16.1 | 1.00x | 1.59x | 2.03x | 1.74x |
| `stream6` | 0.792 | 1.00x | 1.24x | 1.47x | 1.38x |
| `verify1` | 1.82e+04 | 1.01x | 1.42x | 1.05x | 1.44x |
| `xchacha20` | 1.26e+03 | 0.99x | 0.97x | 1.06x | 1.05x |
| `xof2` | 1.31 | 0.95x | 1.04x | 1.61x | 1.28x |
| `xof_shake128` | 4.49 | 0.99x | 1.10x | 1.92x | 1.36x |
| `xof_shake256` | 4.63 | 0.96x | 1.07x | 1.88x | 1.31x |
| `xof_turboshake128` | 2.35 | 1.02x | 1.10x | 1.13x | 1.33x |
| `xof_turboshake256` | 2.35 | 1.00x | 1.10x | 1.12x | 1.33x |
| **geomean vs native** | 1.00x | **0.989x** | **1.527x** | **1.766x** | **1.672x** |

</details>

## Where AOT-C does not win

Tests where AOT-C takes more than 2% longer than another Wasm engine:

| Machine | Faster engine | Tests (AOT-C time / its time) |
|---|---|---|
| AMD EPYC Zen 5 | V8 | `scalarmult7` 1.04x, `scalarmult6` 1.04x, `scalarmult5` 1.04x, `box_easy` 1.04x, `box` 1.04x, `box7` 1.04x, `box8` 1.04x, `scalarmult8` 1.04x, `box2` 1.03x, `kx` 1.03x, `scalarmult` 1.03x, `box_seal` 1.02x |
| AMD EPYC Zen 5 | Wasmtime | none |
| AMD EPYC Zen 5 | cleverWASM JIT | none |
| Apple M5 Max | V8 | `codecs2` 1.38x, `codecs3` 1.32x, `hash3` 1.09x |
| Apple M5 Max | Wasmtime | `hash3` 1.14x, `auth6` 1.12x, `kdf_hkdf4` 1.07x, `auth` 1.05x, `kdf_hkdf` 1.04x |
| Apple M5 Max | cleverWASM JIT | `codecs2` 1.17x |
| AMD EPYC Zen 5, wide | Wasmtime | `scalarmult5` 1.03x, `box8` 1.03x, `box_easy` 1.02x, `box7` 1.02x, `box2` 1.02x |
| Apple M5 Max, wide | Wasmtime | `auth6` 1.13x, `hash3` 1.11x, `kdf_hkdf4` 1.08x, `auth` 1.05x, `kdf_hkdf` 1.05x |

- **X25519 on Zen 5**: V8 is 3 to 4% faster in the portable build, in nearly every test built on it. Guard mode
  leaves no check in those loops, and the cause is not known.
- **Some SHA-2, HMAC and HKDF tests on M5** favour Wasmtime, and the two shortest string-coding tests favour V8.
- **Checked mode** takes about a fifth longer than guard mode on average. It is slower than V8 on both machines, and
  slower than Wasmtime on M5 Max.
- **Relaxed traps** gain little: nothing on average on Zen 5, about 2% on M5 Max. Guard mode with exact
  traps is the one to use.
- **Some wins over native C are not AOT-C's merit.** `core4`, `core6`, `stream5` and `stream6` on Zen 5 beat the
  standard native build only because Clang's SLP vectorizer slows that build down. The "no SLP" column shows it.

## Compile time

Median over the 106 `lime1` modules (median size 41 KiB), in milliseconds:

| | Zen 5 | M5 Max |
|---|---:|---:|
| Emit C (read, validate, write the file) | 2.9 | 6.9 |
| clang -O3 on that C (8 and 10 compilers running at once) | 1420 | 843 |
| V8, optimizing compiler only | 15.3 | 12.0 |
| `wasmtime compile`, whole process, all cores | 17.3 | 17.7 |

AOT-C pays about a second of clang per module, once, at build time. The JIT does not report its compile
time, so this is a whole process instead, from start to exit, for `misuse`, a module that does no work (median of 30 runs, Wasmtime's
cache off):

| | Zen 5 (one CPU) | M5 Max |
|---|---:|---:|
| Native C | 0.9 | 3.1 |
| AOT-C | 0.7 | 2.8 |
| cleverWASM JIT | 7.8 | 7.8 |
| Wasmtime | 29.3 | 14.6 |
| V8 | 56.4 | 41.1 |

## Using the emitted C

```sh
clang -O3 -march=native -DCW_AOT_GUARD_MEM -fno-slp-vectorize -fstack-clash-protection host.c
```

`host.c` includes the emitted file and calls it:

```c
#include "module.c"              /* first: guard mode needs _GNU_SOURCE on Linux */
int main(void) {
  static cw_ctx_t c;             /* one per instance; must start zeroed */
  cw_init(&c);                   /* memory, globals, data segments, start function */
  uint64_t r = cw_exp_add(&c, 1, 2);
  if (c.trap) return 1;          /* 0: the call returned normally */
  cw_free(&c);
  return r == 3 ? 0 : 1;
}
```

| Macro | Effect |
|---|---|
| none | Every access is checked. The host supplies `c.mem` and `c.mem_len`. Deep recursion is **not** caught. |
| `-DCW_AOT_GUARD_MEM` | No check in the code. Each memory sits in an 8 GiB + 64 KiB reservation, and a fault becomes a Wasm trap. Stack exhaustion becomes trap 6. 64-bit POSIX, little-endian, GCC or Clang, 64 KiB Wasm pages; anything else falls back to checked mode. |
| `-DCW_AOT_RELAXED_TRAPS` | With guard mode: lets the compiler delete an unused load, reorder accesses around a trap, or merge accesses. Results of calls that do not trap are unchanged. A trapping call may leave different memory behind, and one whose only fault is an unused load may not trap. Not conformant, so it is never the default. |
| `-DCW_AOT_GENERIC_SIMD` | Portable C for simd128 instead of NEON or SSE. |

- **Imports.** A function import `module.name` becomes
  `extern uint64_t cw_import_module_name(cw_ctx_t *, uint8_t *mem, ...)`. Other imports are refused.
  `tools/bench_libsodium_96.py` contains a small WASI host as an example.
- **Instances** share nothing. Memory, globals, tables and dropped segments belong to the `cw_ctx_t`, so
  several can run at once, one thread each. It can exceed 64 KiB with a large table:
  make it static or allocate it.
- **Extra results** of multi-value functions are in `cw_mr[]`, one copy per thread.
- **Signals.** Guard mode installs `SIGSEGV` and `SIGBUS` handlers. Faults outside its own
  reservations go to the handlers that were installed before.
- **Trap codes.** 1 unreachable, 2 division by zero, 3 integer overflow, 4 out of bounds, 6 stack
  exhausted, 8 to 10 indirect call, 11 table access, 23 no memory available, 24 unsupported.
- **Limits.** 4,096 functions, 1,024 locals, 256 globals, 16,384 table entries, 512 each of types,
  exports and data segments, 1,024 nested blocks, 256 operands on the stack. Larger modules are refused
  with status 145. Table instructions other than `table.get` and `table.set`, 64-bit memory and several
  memories are refused with status 24.
- **Floating point** is strict: `-ffast-math` is a compile error, and contraction to FMA is turned
  off in the emitted file. Only relaxed-simd may fuse.

### The two extra flags

`-fno-slp-vectorize`: Clang's SLP vectorizer packs scalar add-rotate-xor and 64-bit limb code into
vectors and makes it slower. On Zen 5, in a separate experiment, turning it off took the suite to 0.961x of its time and
`chacha20` from 538 to 331 µs. It slows some native code too: `core4` takes 0.19 µs with it and 0.07 without. Outside cryptography it matters less: ten other workloads came out at
0.995x on Zen 5 and 0.970x on M5, with SHA-256 18% slower on M5 in that set. Try your own module both ways. GCC does not need
it. To keep the comparison fair, the tables have a second native column built with the same flag.

`-fstack-clash-protection` (Linux): makes large frames touch every page, so deep recursion cannot
jump over the stack's guard page. It cost nothing measurable (0.998x). Apple's compilers always do this.

## What is proven and what is tested

`src/aot_c_laws.clvr` states 26 laws about the arithmetic in the emitted C, each next to the C line
it models: bounds checks, the guard region, `memory.grow`, shifts and rotates, 128-bit operations,
float truncation. All are proven, none vacuously. The emitter has no trap site
(`--require-noabort`), no `unsafe` and no heap allocation. The laws cover that arithmetic, not the emitter as
a whole, the C compiler or the signal handling. Those are tested:

```sh
export CLEVER_BIN=/path/to/clever                       # 0.3.1
tools/verify_all_proofs.sh src/aot_c_laws.clvr          # without a file name: every law file
python3 tests/conformance/test_aot_c.py                 # every mode against the interpreter and V8
```

## Reproducing this page

```sh
git clone https://github.com/jedisct1/libsodium && git -C libsodium checkout 2a15872a

mkdir -p out/aot
$CLEVER_BIN c src/api.clvr -o out/aot/cw_interp.c --require-noabort
$CLEVER_BIN header src/api.clvr -o out/aot/cw_interp.h
clang -O2 -std=c11 -w -Iout/aot tests/conformance/w3_aot_emit.c out/aot/cw_interp.c -lm -o out/aot/emit
tools/build_cli.sh                                      # out/clever-wasm, the JIT

B="python3 tools/bench_libsodium_96.py"; W=/tmp/lsbench
E="--cw-jit out/clever-wasm --node $(command -v node) --wasmtime $(command -v wasmtime)"
$B build  --work $W --libsodium libsodium --zig zig     # Zig 0.17.1
$B aot    --work $W --emit out/aot/emit
$B verify --work $W $E
$B bench  --work $W $E --trials 5 --pin 2               # --pin needs Linux
$B startup --work $W $E --pin 2
$B report --work $W
```

`bench --add` adds trials to an earlier run. The tables use `--trials 10 --pin 2` on Zen 5, and
`--trials 7` followed by `--trials 7 --add` on M5 Max. `build --wasm-from DIR` reuses another machine's Wasm
files; both tables here come from byte-identical ones.

### How it is measured

- Each test times its own main function and prints picoseconds per iteration. Startup and compilation are
  not included.
- Engines take turns within each round, and the fastest run counts. Both machines were
  running other jobs, which can only add time. The native programs are the same files in both
  feature sets, which gives a check on the noise: their two
  best times differ by more than 8% in 2 of 97 tests on Zen 5 and in 4 on M5 Max.
- V8 runs its optimizing compiler only (`--no-liftoff --no-wasm-lazy-compilation`), finished before timing starts. This
  is its best case. Wasmtime uses its default settings (Cranelift, speed).
- Native C is libsodium's own Zig build, `ReleaseFast`, `-Dcpu=native`. It picks hand-written
  AES-NI, AVX2, AVX-512, NEON and SHA code at run time. The Wasm build has none of that, only portable C.
- A row is left out if any engine failed verification or did less than 100 µs of
  measured work. Nothing is left out for being slow.
