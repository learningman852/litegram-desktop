#!/usr/bin/env bash
# This file is part of Telegram Desktop,
# the official desktop application for the Telegram messaging service.
#
# For license and copyright information please follow this link:
# https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL

# Rust 依赖从缓存源码重新构建，空模块也必须保留；.git 和 target 不属于源码。
# 第二个参数指定生成 wallet_engine.cpp 的布局。
cd "$1" || exit
binding=$2
shift 2
sources=(
  '(' -path './tlottie/*' -o -path './wallet-engine/*' \
    -o -path './tinyasr/*' -o -path './tinylid/*' \
    -o -path './tmath/*' -o -path './tmarkdown/*' ')'
)
find . \
  '(' \
    '(' "${sources[@]}" \
      '(' -name '.git' -o -path '*/.git/*' -o -name 'target' -o -path '*/target/*' ')' \
    ')' \
    -o '(' \
      ! '(' "$@" -o -path "./$binding/src/wallet_engine/wallet_engine.cpp" -o "${sources[@]}" ')' \
      -type f \
    ')' \
    -o '(' -empty ! "${sources[@]}" ')' \
  ')' \
  -delete
