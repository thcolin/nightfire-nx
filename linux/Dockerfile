# What the Linux x86-64 build and its headless runs need: clang, SDL2, and
# Mesa's EGL for the GL back end (the GPU through /dev/dri, or llvmpipe).
#
#   docker build -t nightfire-linux linux
FROM ubuntu:24.04

RUN apt-get update \
 && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
      build-essential clang lld cmake ninja-build pkg-config ccache gdb git \
      libsdl2-dev libepoxy-dev libssl-dev libegl-dev libgl-dev \
      libegl1 libegl-mesa0 libgl1-mesa-dri libgbm1 mesa-utils \
      python3 python3-numpy python3-pil python3-capstone rsync \
 && rm -rf /var/lib/apt/lists/*
