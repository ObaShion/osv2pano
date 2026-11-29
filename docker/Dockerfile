# osv2pano with CUDA + NVDEC/NVENC (Linux host with an NVIDIA GPU and the NVIDIA Container Toolkit)
#
#   docker build -t osv2pano -f docker/Dockerfile .
#   docker run --rm --gpus all -v "$PWD:/data" osv2pano /data/footage -o /data/pano
FROM nvidia/cuda:12.8.1-devel-ubuntu24.04 AS build
RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
        cmake ninja-build pkg-config g++ \
        libavformat-dev libavcodec-dev libavutil-dev libswscale-dev \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY CMakeLists.txt ./
COPY src src
COPY tests tests
RUN cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release && cmake --build build \
    && ctest --test-dir build --output-on-failure

# the CUDA runtime is linked statically; the driver libraries come from the NVIDIA Container Toolkit
FROM ubuntu:24.04
RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
        libavformat60 libavcodec60 libavutil58 libswscale7 \
    && rm -rf /var/lib/apt/lists/*
# NVDEC / NVENC need the "video" driver capability
ENV NVIDIA_VISIBLE_DEVICES=all NVIDIA_DRIVER_CAPABILITIES=compute,utility,video
COPY --from=build /src/build/osv2pano /usr/local/bin/osv2pano
WORKDIR /data
ENTRYPOINT ["osv2pano"]
