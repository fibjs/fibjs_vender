#!/bin/bash

set -ev

DIST_DIR="bin/${BUILD_OS}_${BUILD_ARCH}_${BUILD_TYPE}"

# Test binaries to run. exlib covers the fiber scheduler and the service
# lifecycle; its guard page test forks a child, so the iPhone targets keep
# running jssdk only.
DIST_EXECS="${DIST_DIR}/jssdk_test"

if [[ $BUILD_TARGET != 'iphone' && $BUILD_TARGET != 'iphone-simulator' ]]; then
    DIST_EXECS="${DIST_EXECS} ${DIST_DIR}/exlib_test"
fi

# TEST_SCOPE=exlib keeps only the scheduler suite.  A target whose system page
# size is 64 KiB cannot run the V8 based jssdk test in a debug build at all (V8
# trips its ActiveSystemPages limit before the first test), so the exlib suite is
# the only meaningful signal there.
if [[ $TEST_SCOPE == 'exlib' ]]; then
    DIST_EXECS="${DIST_DIR}/exlib_test"
fi

if [[ $HOST_OS == 'Linux' ]]; then
    CUR=`pwd`

    # gtest's CapturedStream prefers /data/local/tmp on Android, but the
    # Docker/QEMU test environment has no such directory. TMPDIR is honored by
    # gtest and points at a writable location inside the container.
    DOCKER_TEST_ENV=""
    if [[ $BUILD_TARGET == 'android' ]]; then
        DOCKER_TEST_ENV="-e TMPDIR=/tmp"
    fi

    docker run -t --rm --privileged ${DOCKER_TEST_ENV} -v ${CUR}:${CUR} fibjs/${BUILD_TARGET}-build-env:${BUILD_ARCH} bash -c "set -e; cd ${CUR}; for exec in ${DIST_EXECS}; do \$exec; done"
elif [[ $BUILD_TARGET == 'iphone-simulator' ]]; then
    # iOS Simulator testing using shared script
    for exec in ${DIST_EXECS}; do
        bash ./vender/build_tools/scripts/ios-simulator-run.sh "${exec}"
    done
else # Windows/Darwin (native)
    for exec in ${DIST_EXECS}; do
        $exec
    done
fi

exit 0;
