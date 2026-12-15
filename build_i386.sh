#!/bin/bash
# MUPIX i386 Build script (Legacy wrapper for new Makefile)

# Make sure we are in the project root
cd "$(dirname "$0")"

# Run the new Makefile
make ARCH=i386

if [ $? -eq 0 ]; then
    echo "MUPIX built successfully: kernel.bin"
else
    echo "Build failed!"
    exit 1
fi
