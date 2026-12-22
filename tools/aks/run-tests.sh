#!/bin/sh
# SPDX-License-Identifier: MIT-0
#
# The key store's host tests (tools/aks/README.md): upstream's two, unchanged, against the files this kernel builds, and
# Scion's own. Needs python3 and clang++; no kernel is built. On a Mac upstream's tests run as they are; elsewhere clang++
# and c++ are wrapped, because they name the optional callbacks to Apple's linker (-Wl,-U,_name) and mark them weak_import:
# with an ELF linker the same thing is a weak reference.
set -e
D=$(cd "$(dirname "$0")" && pwd)
O=$(mktemp -d "${TMPDIR:-/tmp}/aks-tests.XXXXXX")
trap 'rm -rf "$O"' EXIT
CLANG=${CLANGXX:-$(command -v clang++ || command -v clang++-18)}
cp "$D"/../../iokit/Kernel/arm/NativeKeyStore* "$D"/../../iokit/Kernel/arm/SweetKeyStore* "$D"/test_*.py "$O"/
if [ "$(uname)" != Darwin ]; then
	mkdir "$O/bin"
	cat > "$O/bin/clang++" <<-EOF
		#!/bin/sh
		for a; do shift; case \$a in -Wl,-U,_*) ;; *) set -- "\$@" "\$a";; esac; done
		exec "$CLANG" -Dweak_import=weak "\$@"
	EOF
	cp "$O/bin/clang++" "$O/bin/c++"
	chmod +x "$O/bin/clang++" "$O/bin/c++"
	PATH=$O/bin:$PATH
	export PATH
fi
python3 "$O/test_closed_boundary.py"
python3 "$O/test_keybag_crypto.py"
"$CLANG" -std=c++17 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -DNATIVE_AKS_HOST_TEST=1 \
	-I"$D/host" -I"$O" -o "$O/keystore" "$D/keystore_host_test.cpp" "$O/SweetKeyStore.cpp" "$O/SweetKeyStoreBinding.cpp" "$O/NativeKeyStoreEvents.cpp"
"$O/keystore"
