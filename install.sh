#!/bin/bash
set -euo pipefail

# Ariadne: build and install everything
# Usage: ./install.sh

cd "$(dirname "$0")"

echo "Building ariadne..."
make -j"$(nproc)"

echo "Installing all binaries..."
make install-all -j"$(nproc)"

echo "Done. Run from ~/ariadne/ariadne"