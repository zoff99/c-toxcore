#! /bin/bash

# Compile toxcore and toxav with Fil-C (https://fil-c.org), a memory safe C
# compiler, and run the tests with it. Any out of bounds access or use after
# free in toxcore, toxav or one of the libraries stops the test with a
# "filc panic" and a stack trace.
#
# usage:
#   ./run_docker_filc.sh build     build the docker image (once): the Fil-C
#                                  compiler and all libraries compiled with it
#   ./run_docker_filc.sh           compile toxcore with Fil-C and run the
#                                  auto tests, the gtest unit tests and the
#                                  tests in unit_test/
#   ./run_docker_filc.sh custom    the same, and also the tests in
#                                  custom_tests/ (slow)
#   ./run_docker_filc.sh heavy [seconds]
#                                  compile toxcore with Fil-C and run only the
#                                  heavy tests in filc_heavy/ (fuzz harnesses,
#                                  damaged packets, call churn). every job
#                                  runs for [seconds], default 120
#
# logs are left in .localrun/artefacts/filc/

_HOME2_=$(dirname $0)
export _HOME2_
_HOME_=$(cd $_HOME2_;pwd)
export _HOME_

echo $_HOME_
cd $_HOME_

if [ "$1""x" == "buildx" ]; then
    docker build -f Dockerfile_filc_ub22 -t ctoxcore_001_filc_ub22 .
    exit $?
fi

run_custom_tests_=0
if [ "$1""x" == "customx" ]; then
    run_custom_tests_=1
fi

run_heavy_tests_=0
heavy_seconds_=120
if [ "$1""x" == "heavyx" ]; then
    run_heavy_tests_=1
    if [ "$2""x" != "x" ]; then
        heavy_seconds_="$2"
    fi
fi

# docker info

mkdir -p $_HOME_/artefacts
mkdir -p $_HOME_/script
mkdir -p $_HOME_/workspace

echo '#! /bin/bash

## ----------------------
numcpus_=$(nproc)
quiet_=1
## ----------------------

echo "hello"

export TEST_MAX_TIME=$[10*60] # 10 minutes, for each custom test
export CTEST_TIMEOUT=300      # seconds, for each auto test. Fil-C is 2 to 4 times slower

redirect_cmd() {
    if [ "$quiet_""x" == "1x" ]; then
        "$@" > /dev/null 2>&1
    else
        "$@"
    fi
}

export CC="$FILC_CC"
export CXX="$FILC_CXX"
export PKG_CONFIG_PATH="$FILC_DEPS"/lib/pkgconfig

echo ""
echo ""
echo "--------------------------------"
echo "Fil-C clang version:"
"$CC" --version
echo "--------------------------------"
echo ""
echo ""

mkdir -p /artefacts/filc/
rm -f /artefacts/filc/*

cd /c-toxcore

rm -Rf /workspace/_build/
rm -Rf /workspace/_install/
rm -Rf /workspace/auto_tests/
rm -Rf /workspace/cmake/
rm -f  /workspace/CMakeLists.txt
rm -Rf /workspace/custom_tests/
rm -Rf /workspace/unit_test/
rm -Rf /workspace/third_party/googletest

echo "make a local copy ..."
redirect_cmd rsync -avz --exclude=".localrun" ./ /workspace/

cd /workspace/

# toxcore cmake compiles gtest from here, with the Fil-C compiler
mkdir -p third_party
ln -s /opt/googletest third_party/googletest

filc_flags_="-g -O2 -DTOX_CAPABILITIES_ACTIVE -Wno-everything"

echo ""
echo "#########################"
echo "  compile toxcore with Fil-C"
echo "#########################"

cmake -B_build -H. -GNinja \
    -DCMAKE_C_COMPILER="$CC" \
    -DCMAKE_CXX_COMPILER="$CXX" \
    -DCMAKE_BUILD_TYPE=RelWithDebInfo \
    -DCMAKE_INSTALL_PREFIX:PATH="$PWD/_install" \
    -DCMAKE_C_FLAGS="$filc_flags_" \
    -DCMAKE_CXX_FLAGS="$filc_flags_ -isystem /opt/googletest/googletest/include" \
    -DMIN_LOGGER_LEVEL=INFO \
    -DENABLE_SHARED=OFF \
    -DENABLE_STATIC=ON \
    -DMUST_BUILD_TOXAV=ON \
    -DNON_HERMETIC_TESTS=OFF \
    -DSTRICT_ABI=OFF \
    -DTEST_TIMEOUT_SECONDS="$CTEST_TIMEOUT" \
    -DUSE_IPV6=OFF \
    -DAUTOTEST=ON \
    -DBOOTSTRAP_DAEMON=OFF \
    -DBUILD_MISC_TESTS=OFF \
    -DBUILD_FUN_UTILS=OFF > /artefacts/filc/cmake.log 2>&1 || { cat /artefacts/filc/cmake.log ; echo "ERR: cmake failed" ; exit 1 ; }

grep -i "gtest" /artefacts/filc/cmake.log

cd _build
ninja install -j"$numcpus_" > /artefacts/filc/build.log 2>&1 || { grep -B2 -A12 "error" /artefacts/filc/build.log | head -100 ; echo "ERR: compiling toxcore with Fil-C failed, see artefacts/filc/build.log" ; exit 1 ; }
echo "compiled OK"

result_=0

if [ "$RUN_HEAVY_TESTS""x" == "1x" ]; then

/bin/bash /c-toxcore/.localrun/filc_heavy/run_heavy.sh
if [ $? -ne 0 ]; then
    echo "ERR: heavy tests failed (see artefacts/filc/heavy_*.log)"
    result_=1
fi

else

echo ""
echo "#########################"
echo "  auto tests and gtest unit tests"
echo "#########################"

# not too many at once: the tests wait on timers, and Fil-C is slower
ctest -j"$numcpus_" --output-on-failure --timeout "$CTEST_TIMEOUT" --repeat until-pass:2 > /artefacts/filc/ctest.log 2>&1
ctest_rc_=$?
cp Testing/Temporary/LastTest.log /artefacts/filc/ctest_LastTest.log 2>/dev/null
grep -E "Test +#|tests passed|tests failed|\(Failed\)|\(Timeout\)|\(SEGFAULT\)|\(Child aborted\)|Subprocess" /artefacts/filc/ctest.log
if [ $ctest_rc_ -ne 0 ]; then
    echo "ERR: ctest failed (see artefacts/filc/ctest.log)"
    result_=1
fi

echo ""
echo "#########################"
echo "  tests in unit_test/"
echo "#########################"

cd /workspace/
if [ -e unit_test/Makefile ]; then
    # HINT: these tests are compiled with -D_GNU_SOURCE, and network.c then
    #       takes strerror_r() to be the GNU one that returns a char pointer.
    #       That is only so with glibc. Fil-C comes with musl, where it is
    #       always the POSIX one. Fix that here, in the copy in /workspace only.
    sed -i -e "s/^#ifdef _GNU_SOURCE\$/#if defined(_GNU_SOURCE) \&\& defined(__GLIBC__)/" \
        amalgamation/*.c toxcore/network.c

    cd unit_test
    make CC="$CC" test test_static > /artefacts/filc/unit_test.log 2>&1
    unit_rc_=$?
    grep -a -E "passed|FAILED|GRAND TOTAL|Individual tests|Suites:| error: " /artefacts/filc/unit_test.log
    if [ $unit_rc_ -ne 0 ]; then
        echo "ERR: tests in unit_test/ failed (see artefacts/filc/unit_test.log)"
        result_=1
    fi
fi

fi

if [ "$RUN_CUSTOM_TESTS""x" == "1x" ]; then

echo ""
echo "#########################"
echo "  tests in custom_tests/"
echo "#########################"

cd /workspace/
export PKG_CONFIG_PATH="$PWD"/_install/lib/pkgconfig:"$FILC_DEPS"/lib/pkgconfig
pkgs_="toxcore libavcodec libavutil x264 opus vpx libsodium"

: > /artefacts/filc/custom_tests.log
TIMEOUT_DETECTED_EXIT=124
for i in $(ls -1 ./custom_tests/*.c) ; do
    echo "CCC:--------------- ""$i"" ---------------"
    rm -f test
    "$CC" -g -O2 -Wno-everything \
    $(pkg-config --cflags $pkgs_) \
    "$i" \
    $(pkg-config --static --libs $pkgs_) \
    -lpthread -lm \
    -o test >> /artefacts/filc/custom_tests.log 2>&1
    if [ ! -e test ]; then
      echo "ERR:--------------- ""$i"" does not compile ---------------"
      result_=1
      continue
    fi
    echo "RUN:--------------- ""$i"" ---------------"
    echo "RUN:--------------- ""$i"" ---------------" >> /artefacts/filc/custom_tests.log
    timeout -v -k 1 ${TEST_MAX_TIME} ./test >> /artefacts/filc/custom_tests.log 2>&1
    rc=$?
    if [ $rc -eq "$TIMEOUT_DETECTED_EXIT" ]; then
      echo "TIMEOUT:------------- $i -----------------"
      continue
    elif [ $rc -ne 0 ]; then
      echo "ERR:--------------- ""$i"" --------------- exit code $rc"
      tail -40 /artefacts/filc/custom_tests.log
      result_=1
    else
      echo "OK :*************** ""$i"" ***************"
    fi
done

fi

echo ""
echo "#########################"
echo "  Fil-C result"
echo "#########################"

# a Fil-C panic about memory safety ends with this line. A test that calls
# abort() (a failed assert) also panics, but with "user thwarted themselves".
panics_=$(cat /artefacts/filc/*.log 2>/dev/null | grep -a -c "thwarted a futile attempt to violate memory safety")
aborts_=$(cat /artefacts/filc/*.log 2>/dev/null | grep -a -c "filc panic: user thwarted themselves")
echo "memory safety panics : $panics_"
echo "aborts (asserts)     : $aborts_"

if [ "$panics_" != "0" ]; then
    echo ""
    echo "ERR: Fil-C found memory safety errors:"
    grep -a -B30 "thwarted a futile attempt to violate memory safety" /artefacts/filc/*.log | grep -a -E "filc safety error|filc panic|^[^ ]*-    \(" | head -200
    result_=1
fi

chmod a+rwx -R /workspace/
chmod a+rwx -R /artefacts/

if [ $result_ -ne 0 ]; then
    echo ""
    echo "ERR: there were errors, logs are in .localrun/artefacts/filc/"
    exit 1
fi

echo ""
echo "OK : all tests passed with Fil-C"

' > $_HOME_/script/do_it___external.sh

chmod a+rx $_HOME_/script/do_it___external.sh


system_to_build_for="ctoxcore_001_filc_ub22"

# no terminal when started from CI
tty_flags_=""
if [ -t 0 ]; then
    tty_flags_="-ti"
fi

cd $_HOME_/
docker run $tty_flags_ --rm \
  -v $_HOME_/artefacts:/artefacts \
  -v $_HOME_/script:/script \
  -v $_HOME_/../:/c-toxcore \
  -v $_HOME_/workspace:/workspace \
  -e RUN_CUSTOM_TESTS="$run_custom_tests_" \
  -e RUN_HEAVY_TESTS="$run_heavy_tests_" \
  -e HEAVY_SECONDS="$heavy_seconds_" \
  "$system_to_build_for" \
  /bin/sh -c "/bin/bash /script/do_it___external.sh"
