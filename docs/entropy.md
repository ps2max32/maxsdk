# Persistent getentropy

This opt-in provider runs on the EE in standalone and MXOS programs. Provision
a writable slot 1 memory card once. Subsequent launches use the card without
a host random file, network service or kernel change. Other programs retain
their existing libc behavior.

## Build and link

Use the usual MaxSDK LLVM environment and installed picolibc headers and
libraries. The optional target expects a Mbed TLS 3.6 source tree at
`$PS2MAX/libs/mbedtls` (tested with tag `mbedtls-3.6.8`). Override this
with `MBEDTLS=/path/to/mbedtls` on the make command line if needed.

```sh
make entropy
make entropy-check
```

Link `$PS2MAX/build/libs/maxsdk/mxentropy.o` directly before the libc
archives in either profile. Omit any other definition of getentropy. The
object includes private Mbed TLS code. Keep the applicable Mbed TLS license
and notices when distributing it. The provider needs the normal MaxSDK
constructor sequence and thread context. Do not call it from an interrupt.

## Provision a fresh card directory

1. Stop other card users. Use the MXBOOT installer command `list mc0:`
   and verify that the card is readable and MXRNG is absent. Never format
   the card or overwrite a live installation.
2. In a private, temporary host directory served only to this console, run
   `python3 "$PS2MAX/libs/maxsdk/tools/entropy-seed.py" seed`.
   The tool creates a new directory and uses the host OS random source.
3. On a trusted link, run the installer command
   `copydir host:seed mc0:/MXRNG`. Verify two successful 96-byte transfers
   named A and B. Remove the staged files immediately, even on failure.
   Generate a fresh pair for each card or retry. Never log or commit them.

## Test

Run `entropy/check-standalone.elf` with a standalone loader or
`entropy/check-mxos.elf` under MXOS from the build directory. Each launch
should print one active generation, ENTROPY PASS and exit 0. Launch twice
on the same card and check that the generation increases and slots alternate.
On a disposable test card, corrupt one record and confirm startup exits 70
before main. Keep the card inserted throughout the run.

## State and recovery

A record contains eight bytes of magic (MXRNGv1 plus NUL), a little-endian
64-bit generation starting at one, 48 seed bytes and a SHA-256 digest of
the preceding 64 bytes. A blank slot is all zero. With two valid adjacent
generations the newer one wins. Other inconsistent pairs fail closed.

Before picolibc initializes its stack guard, a constructor obtains the
`mc0:/MXRNG/busy` directory lock and seeds a per-process AES-256 CTR_DRBG.
It generates the next seed first, writes and reads back the alternate slot,
then clears and checks the old slot before releasing the lock. After 4096
successful nonempty requests the next request repeats the transaction.
Requests over 256 bytes fail with EIO. Initialization failure exits 70.
Later rotation failure returns -1 with EIO and leaves the caller buffer alone.

An interrupted writer can leave a stale lock or partial record. The provider
never steals the lock. Check the card and stop all users before recovery.
For suspect state, retire the entire MXRNG directory and provision fresh
files. Never restore an earlier pair or reuse a copied card.

This is deterministic expansion of the original secret. Rotation adds no
independent entropy. Anyone who obtains a seed can predict subsequent state.
The checksum detects accidental damage only. Readback cannot guarantee
power-loss durability or physical erasure. A cloned card, rollback or saved
machine state can repeat output. Use this for homebrew runtime compatibility
and avoid relying on it for high-value secrets.
