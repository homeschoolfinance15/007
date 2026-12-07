# 3DS toolchain for the native port: devkitARM + libctru + citro3d (3ds-dev)
# and makerom (CIA packaging). Works on x86-64 and ARM64 hosts.
#   podman build -t local/daed3ds -f port/container/3ds-build.Containerfile .
FROM docker.io/devkitpro/devkitarm:latest
RUN apt-get update -qq && DEBIAN_FRONTEND=noninteractive apt-get install -y -qq git g++ make python3 python3-pyelftools >/dev/null
RUN git clone --depth 1 https://github.com/3DSGuy/Project_CTR /tmp/Project_CTR \
 && cd /tmp/Project_CTR/makerom && make deps -j8 >/dev/null 2>&1 && make -j8 >/dev/null 2>&1 \
 && cp bin/makerom /usr/local/bin/ && rm -rf /tmp/Project_CTR && test -x /usr/local/bin/makerom
