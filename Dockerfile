# Portable multi-stage development environment for FireHD10-DL165
# Works with both Podman (Fedora default) and Docker:
#   podman build --target core-dev    -t dl165-core .
#   podman build --target android-dev -t dl165-android .
#   podman build --target kernel-dev  -t dl165-kernel .

# ---------------------------------------------------------------------------
# Stage 1: core-dev (Phase 1 — C/CMake + SDL2 preview + FunctionFS daemon)
# ---------------------------------------------------------------------------
FROM fedora:41 AS core-dev

RUN dnf -y install --setopt=install_weak_deps=False \
        gcc gcc-c++ clang cmake ninja-build make pkgconf-pkg-config \
        SDL2-devel libaio-devel libusb1-devel kernel-headers \
        usbutils git gdb strace python3 curl unzip \
    && dnf clean all

WORKDIR /workspace

# ---------------------------------------------------------------------------
# Stage 2a: android-build (Android API 30 SDK, Build-Tools & NDK — no emulator)
# ---------------------------------------------------------------------------
FROM core-dev AS android-build

ENV JAVA_HOME=/usr/lib/jvm/java-17-openjdk \
    ANDROID_SDK_ROOT=/opt/android-sdk \
    ANDROID_HOME=/opt/android-sdk \
    PATH="/opt/android-sdk/cmdline-tools/latest/bin:/opt/android-sdk/platform-tools:/opt/android-sdk/emulator:${PATH}"

RUN dnf -y install --setopt=install_weak_deps=False \
        java-17-openjdk-devel \
    && dnf clean all

# Install Android command-line tools (update zip revision if Google rotates it)
ARG CMDLINE_TOOLS_URL="https://dl.google.com/android/repository/commandlinetools-linux-11076708_latest.zip"
RUN mkdir -p "${ANDROID_SDK_ROOT}/cmdline-tools" \
    && curl -sSL "${CMDLINE_TOOLS_URL}" -o /tmp/cmdline-tools.zip \
    && unzip -q /tmp/cmdline-tools.zip -d "${ANDROID_SDK_ROOT}/cmdline-tools" \
    && mv "${ANDROID_SDK_ROOT}/cmdline-tools/cmdline-tools" "${ANDROID_SDK_ROOT}/cmdline-tools/latest" \
    && rm -f /tmp/cmdline-tools.zip

# Accept licenses and install API 30 SDK, Build-Tools, and NDK
RUN yes | sdkmanager --licenses >/dev/null \
    && sdkmanager \
        "platform-tools" \
        "platforms;android-30" \
        "build-tools;30.0.3" \
        "ndk;25.2.9519653"

WORKDIR /workspace

# ---------------------------------------------------------------------------
# Stage 2b: android-dev (Adds Android 11 AVD Emulator & X11/Qt GUI libs)
# ---------------------------------------------------------------------------
FROM android-build AS android-dev

RUN dnf -y install --setopt=install_weak_deps=False \
        libGL mesa-dri-drivers mesa-vulkan-drivers \
        pulseaudio-libs nss libxkbcommon libX11 libXcursor libXdamage \
        libXext libXfixes libXi libXrandr libXrender libXtst \
    && dnf clean all

RUN sdkmanager \
        "emulator" \
        "system-images;android-30;default;x86_64"

# Pre-create the Fire HD 10 (suez) matching AVD profile (1920x1200, 2 GB RAM)
RUN echo "no" | avdmanager create avd \
        --name suez_api30 \
        --package "system-images;android-30;default;x86_64" \
        --device "pixel_c" \
    && printf "\nhw.ramSize=2048\nhw.lcd.width=1920\nhw.lcd.height=1200\nhw.lcd.density=240\n" \
        >> /root/.android/avd/suez_api30.avd/config.ini

# Runtime X11/Qt shared libraries required by Android Emulator 37's QEMU & Qt XCB plugin
RUN dnf -y install --setopt=install_weak_deps=False \
        libxkbfile libSM libICE xcb-util-cursor xcb-util-image \
        xcb-util-keysyms xcb-util-renderutil xcb-util-wm \
    && dnf clean all

WORKDIR /workspace

# ---------------------------------------------------------------------------
# Stage 3: kernel-dev (Phase 4 — suez Linux 3.18.140 aarch64 kernel build)
# Uses Ubuntu 18.04 host tools + Linaro GCC 6.3.1 aarch64 cross-compiler,
# matching the exact compiler family used by LineageOS 18.1 for suez (3.18.140).
# ---------------------------------------------------------------------------
FROM ubuntu:18.04 AS kernel-dev

ENV DEBIAN_FRONTEND=noninteractive

RUN apt-get update && apt-get install -y --no-install-recommends \
        build-essential bc bison flex libssl-dev libelf-dev cpio \
        liblz4-tool xz-utils perl patch diffutils findutils git \
        python3 ca-certificates \
    && rm -rf /var/lib/apt/lists/*

RUN git clone --depth=1 \
        https://github.com/rockchip-android/gcc-linaro-6.3.1-2017.05-x86_64_aarch64-linux-gnu.git \
        /opt/gcc-linaro-6.3.1 \
    && rm -rf /opt/gcc-linaro-6.3.1/.git

ENV ARCH=arm64 \
    CROSS_COMPILE=/opt/gcc-linaro-6.3.1/bin/aarch64-linux-gnu- \
    PATH="/opt/gcc-linaro-6.3.1/bin:${PATH}"

WORKDIR /workspace
