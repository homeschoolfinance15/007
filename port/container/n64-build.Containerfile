# N64 toolchain for the matching build (make prints MATCH!).
#   podman build -t local/ge007 -f port/container/n64-build.Containerfile .
FROM docker.io/library/ubuntu:22.04
RUN apt-get update -qq && DEBIAN_FRONTEND=noninteractive apt-get install -y -qq binutils-mips-linux-gnu make git python3 build-essential file >/dev/null
