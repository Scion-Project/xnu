<!-- SPDX-License-Identifier: MIT-0 -->
# The key store's sources and tests

`iokit/Kernel/arm/NativeKeyStore*` and, here, `test_closed_boundary.py`, `test_keybag_crypto.py` and `LICENSE` are
[UniXNU/AppleKeyStoreState](https://github.com/UniXNU/AppleKeyStoreState) at `f08daaacce161c5eb462c5fc29fc3aded248e1a9`: original work by its
contributors, BSD-2-Clause-Patent. The tests and all headers but two are byte for byte upstream's. `iokit/Kernel/arm/SweetKeyStore*` and
the rest of this directory are Scion's, MIT-0.

It is a **software** key store. There is no Secure Enclave and no hardware data protection. scion-kernel's `docs/ios27/KEYSTORE.md` says what it does, what is
on by default, and what it does not protect.

| File | |
|---|---|
| `NativeKeyStoreEvents.cpp` | upstream: the service, the user client, the selectors |
| `NativeKeyStoreKeybag.h`, `...KeybagFile.h`, `...Crypto.h`, `...RefKey.h`, `...PasscodePolicy.h`, `...IdentityFile.h` | upstream: the keybag, its file, the primitives, reference keys, passcode rules |
| `SweetKeyStore.cpp` | what iOS 27 asks in its own shapes, and what a phone without a passcode answers |
| `SweetKeyStoreBoard.cpp` | what they need of the kernel and the phone: boot arguments, the hardware number, the file, a clock |
| `SweetKeyStoreBinding.h`, `.cpp` | the one place where a keybag is bound to the phone: the interface, and its software back end |
| `SweetKeyStoreSlots.h` | the keybag's two slots, looked at before the engine gets them |
| `bsd/dev/starlte_chipid.c` | the Galaxy S9's hardware number |

## What was changed upstream

In `NativeKeyStoreEvents.cpp`, `NativeKeyStoreKeybag.h` and `NativeKeyStoreRefKey.h` only; each place says `Scion:`. Without the board's functions they behave as upstream's, and upstream's tests pass on them.

- The board may answer a selector first (`native_aks_board_answer`), choose the state flags of a device without a passcode, gets the service object, and adds to the
  keybag's callbacks (`native_aks_board_callbacks`). All weak.
- The device state reports the failed attempts and the wait in keybag mode; both were always 0.
- `native_aks_unlock_passcode_kernel()`: unlock with a passcode the board has copied in.
- `registerNotificationPort` is accepted.
- A changed passcode is written over the other slot too, so the record of the old one does not stay.
- A record names what it is bound to (`BindRecord`, 24 bytes at 4032 that upstream leaves zero), and a record bound to something else is shut, not misread.
- While the bag is damaged or shut, a key is refused instead of being wrapped with the device key alone.
- A key that cannot be opened because the keybag or the device number is not there at this boot is "not permitted", not an "error":
  securityd deletes an item at an error.
- Buffers of 2 to 4 KB are off the stack: selector 43 was 12.5 KB deep, a change of passcode 12.7, of the 16 KB a kernel thread has. Now 5.9 and 9.5.

To take a newer upstream: copy its files over, apply those places again, set the commit above and in the three files' headers, and run the tests.

## Tests

`sh tools/aks/run-tests.sh` needs python3 and clang++, no kernel build and no Mac. It runs upstream's two files, then `keystore_host_test.cpp`: the same
sources the kernel builds, called through the user client with iOS's argument shapes, each boot a process of its own. It covers the phone without a
passcode, the keychain of the kernel before the component (every class, handle and size it could write), the passcode, writes cut short at every kind of place, the binding, and `passcode-reset=1`.
Not covered: `SweetKeyStoreBoard.cpp` (vnodes, threads, the hardware number), and anything on a phone. Upstream's check that no floating-point instruction is
generated needs Homebrew's `llvm-objdump` and only runs on a Mac.
