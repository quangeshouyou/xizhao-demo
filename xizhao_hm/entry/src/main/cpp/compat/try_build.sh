#!/bin/bash
# 用 OHOS NDK clang 试编译 c_app 后端文件
NDK="/e/Program Files/Huawei/DevEco Studio/sdk/default/openharmony/native"
SRC=/e/yixiang/c_app
COMPAT=/e/yixiang/xizhao_hm/entry/src/main/cpp/compat
OUT=/tmp/xzobj
mkdir -p "$OUT"
FILES="$@"
for f in $FILES; do
  "$NDK/llvm/bin/clang.exe" --target=aarch64-linux-ohos --sysroot="$NDK/sysroot" \
    -O1 -c -w -D_WIN32 -fdeclspec -DUSE_AMALGAMATION -DSQLITE_THREADSAFE=1 -DSQLITE_OMIT_LOAD_EXTENSION \
    -I"$COMPAT" -I"$SRC" "$SRC/$f" -o "$OUT/${f%.c}.o" 2> "$OUT/${f%.c}.err"
  rc=$?
  n=$(grep -c "error:" "$OUT/${f%.c}.err")
  echo "$f rc=$rc errors=$n"
done
