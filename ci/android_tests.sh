#!/usr/bin/env bash
# Runs the test suite with an Android build of copper on a device or an emulator (adb):
#     ci/android_tests.sh copper-android-x86_64.tar.gz
set -euo pipefail
archive=$1
work=$(mktemp -d)
tar xzf "$archive" -C "$work"
d=/data/local/tmp/copper_test
adb shell "rm -rf $d && mkdir -p $d"
adb push "$work/copper/copper" "$d/copper" > /dev/null
adb shell chmod 755 "$d/copper"
adb push tests "$d/" > /dev/null
adb push ci/android_run.sh "$d/" > /dev/null
adb shell "sh $d/android_run.sh $d"
