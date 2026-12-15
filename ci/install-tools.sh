#!/bin/bash
# Installs the build tools for the iOS build WITHOUT Homebrew (brew tried to upgrade cmake/readline
# from source on the CI images and failed on ftp.gnu.org timeouts).
#   cmake 4.5.1 (universal prebuilt)   -> /usr/local/bin/cmake
#   ninja 1.13.2 (prebuilt)            -> /usr/local/bin/ninja
#   uv (astral installer)              -> /usr/local/bin/uv
#   boost 1.89.0 headers + glm 1.0.3 headers -> /opt/homebrew/opt/{boost,glm}/include (paths that
#   ios/CMakeLists.txt hardcodes)
set -euo pipefail

TOOLS="${HOME}/botw-tools"
mkdir -p "$TOOLS"
cd "$TOOLS"

echo "== CMake 4.5.1 =="
if [ ! -x "$TOOLS/cmake-4.5.1-macos-universal/CMake.app/Contents/bin/cmake" ]; then
  curl -fL --retry 4 --retry-delay 3 -o cmake.tar.gz \
    https://github.com/Kitware/CMake/releases/download/v4.5.1/cmake-4.5.1-macos-universal.tar.gz
  tar -xzf cmake.tar.gz
  rm -f cmake.tar.gz
fi
sudo ln -sfn "$TOOLS/cmake-4.5.1-macos-universal/CMake.app/Contents/bin/cmake" /usr/local/bin/cmake
sudo ln -sfn "$TOOLS/cmake-4.5.1-macos-universal/CMake.app/Contents/bin/ctest" /usr/local/bin/ctest
sudo ln -sfn "$TOOLS/cmake-4.5.1-macos-universal/CMake.app/Contents/bin/cpack" /usr/local/bin/cpack

echo "== Ninja 1.13.2 =="
if [ ! -x "$TOOLS/ninja/ninja" ]; then
  curl -fL --retry 4 --retry-delay 3 -o ninja.zip \
    https://github.com/ninja-build/ninja/releases/download/v1.13.2/ninja-mac.zip
  mkdir -p "$TOOLS/ninja"
  unzip -q -o ninja.zip -d "$TOOLS/ninja"
  rm -f ninja.zip
fi
sudo install -m 755 "$TOOLS/ninja/ninja" /usr/local/bin/ninja

echo "== uv =="
if [ ! -x "$HOME/.local/bin/uv" ]; then
  curl -LsSf --retry 4 https://astral.sh/uv/install.sh | sh
fi
sudo install -m 755 "$HOME/.local/bin/uv" /usr/local/bin/uv
if [ -x "$HOME/.local/bin/uvx" ]; then sudo install -m 755 "$HOME/.local/bin/uvx" /usr/local/bin/uvx; fi

echo "== Boost 1.89.0 headers =="
if [ ! -f "$TOOLS/boostroot/include/boost/version.hpp" ]; then
  curl -fL --retry 4 --retry-delay 3 -o boost.tar.bz2 \
    https://archives.boost.io/release/1.89.0/source/boost_1_89_0.tar.bz2
  mkdir -p "$TOOLS/boostroot/include"
  tar -xjf boost.tar.bz2 -C "$TOOLS/boostroot/include" --strip-components=1 boost_1_89_0/boost
  rm -f boost.tar.bz2
fi

echo "== GLM 1.0.3 headers =="
if [ ! -f "$TOOLS/glmroot/include/glm/glm.hpp" ]; then
  curl -fL --retry 4 --retry-delay 3 -o glm.tar.gz \
    https://github.com/g-truc/glm/archive/refs/tags/1.0.3.tar.gz
  tar -xzf glm.tar.gz
  mkdir -p "$TOOLS/glmroot/include"
  cp -R "$TOOLS/glm-1.0.3/glm" "$TOOLS/glmroot/include/"
  rm -f glm.tar.gz
fi

sudo mkdir -p /opt/homebrew/opt
sudo ln -sfn "$TOOLS/boostroot" /opt/homebrew/opt/boost
sudo ln -sfn "$TOOLS/glmroot" /opt/homebrew/opt/glm

echo "== Installed =="
cmake --version | head -1
ninja --version
uv --version
ls -la /opt/homebrew/opt/boost/include/boost/version.hpp /opt/homebrew/opt/glm/include/glm/glm.hpp
