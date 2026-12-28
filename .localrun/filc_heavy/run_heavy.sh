#! /bin/bash

# Heavy tests for toxcore and toxav compiled with Fil-C. Started by
# "run_docker_filc.sh heavy" inside the docker container, after toxcore and
# toxav were compiled and installed with Fil-C.
#
#  1) the fuzz harnesses of toxcore with filc_fuzz_driver.cc as main()
#     (libFuzzer can not be linked with Fil-C)
#  2) chaos_net_test.c: clients on localhost, a share of all received packets
#     is damaged or replayed
#  3) av_churn_test.c: calls started, changed and ended in a loop, with threads
#
# 1) and 2) use a toxcore compiled with FUZZING_BUILD_MODE_UNSAFE_FOR_PRODUCTION
# (no encryption and no MAC), so that damaged packets reach all packet handlers.
#
# every job runs for HEAVY_SECONDS seconds. logs: $HEAVY_LOGS/heavy_*.log
# the input of a fuzz job that failed: $HEAVY_LOGS/heavy_crash_*.bin

src_="${HEAVY_SRC:-/workspace}"
install_="${HEAVY_INSTALL:-/workspace/_install}"
work_="${HEAVY_WORK:-/workspace/_heavy}"
logs_="${HEAVY_LOGS:-/artefacts/filc}"
secs_="${HEAVY_SECONDS:-120}"
deps_="${FILC_DEPS:-/opt/filc_deps}"
CC="${FILC_CC:-/opt/filc/build/bin/clang}"
CXX="${FILC_CXX:-/opt/filc/build/bin/clang++}"
here_=$(cd "$(dirname "$0")" ; pwd)
numcpus_=$(nproc)

fuzz_def_="-DFUZZING_BUILD_MODE_UNSAFE_FOR_PRODUCTION"
flags_="-g -O2 -Wno-everything $fuzz_def_"

rm -Rf "$work_"
mkdir -p "$work_"/bin "$work_"/run/cur "$logs_"
mkdir -p "$work_"/run/tools/toktok-fuzzer/init
mkdir -p "$work_"/run/tools/toktok-fuzzer/corpus/e2e_fuzz_test
cd "$work_" || exit 1

echo ""
echo "#########################"
echo "  heavy: compile toxcore in fuzzing mode with Fil-C"
echo "#########################"

PKG_CONFIG_PATH="$deps_"/lib/pkgconfig cmake -B"$work_"/bfuzz -H"$src_" -GNinja \
    -DCMAKE_C_COMPILER="$CC" \
    -DCMAKE_CXX_COMPILER="$CXX" \
    -DCMAKE_C_FLAGS="$flags_" \
    -DMIN_LOGGER_LEVEL=WARNING \
    -DENABLE_SHARED=OFF \
    -DENABLE_STATIC=ON \
    -DBUILD_TOXAV=OFF \
    -DAUTOTEST=OFF \
    -DDHT_BOOTSTRAP=OFF \
    -DBOOTSTRAP_DAEMON=OFF > "$logs_"/heavy_build.log 2>&1 || { echo "ERR: heavy: cmake failed" ; exit 1 ; }
ninja -C "$work_"/bfuzz toxcore_static >> "$logs_"/heavy_build.log 2>&1 || { echo "ERR: heavy: compiling failed, see heavy_build.log" ; exit 1 ; }

cxxflags_="$flags_ -std=c++17 -I$src_ -I$deps_/include"
libs_="$work_/bfuzz/libtoxcore.a -L$deps_/lib -lsodium -lpthread"

"$CXX" $cxxflags_ -c "$here_"/filc_fuzz_driver.cc -o driver.o >> "$logs_"/heavy_build.log 2>&1 || { echo "ERR: heavy: driver" ; exit 1 ; }
"$CXX" $cxxflags_ -c "$src_"/testing/fuzzing/fuzz_support.cc -o fuzz_support.o >> "$logs_"/heavy_build.log 2>&1 || { echo "ERR: heavy: fuzz_support" ; exit 1 ; }

# HINT: forwarding_fuzz_test is left out, it stops on an assert of its own
harnesses_="testing/fuzzing/toxsave_harness testing/fuzzing/bootstrap_harness
testing/fuzzing/e2e_fuzz_test testing/fuzzing/protodump_reduce
toxcore/DHT_fuzz_test toxcore/group_announce_fuzz_test
toxcore/group_moderation_fuzz_test toxcore/tox_events_fuzz_test"

for h in $harnesses_ ; do
    "$CXX" $cxxflags_ "$src_"/"$h".cc driver.o fuzz_support.o $libs_ -o bin/$(basename "$h") >> "$logs_"/heavy_build.log 2>&1 \
        || { echo "ERR: heavy: $h does not compile, see heavy_build.log" ; exit 1 ; }
done

"$CXX" $cxxflags_ "$src_"/testing/fuzzing/protodump.cc fuzz_support.o $libs_ -o bin/protodump >> "$logs_"/heavy_build.log 2>&1 \
    || { echo "ERR: heavy: protodump does not compile" ; exit 1 ; }

"$CC" $flags_ -I"$src_" -I"$deps_"/include "$here_"/chaos_net_test.c $libs_ -o bin/chaos_net_test >> "$logs_"/heavy_build.log 2>&1 \
    || { echo "ERR: heavy: chaos_net_test does not compile" ; exit 1 ; }

export PKG_CONFIG_PATH="$install_"/lib/pkgconfig:"$deps_"/lib/pkgconfig
pkgs_="toxcore libavcodec libavutil x264 opus vpx libsodium"
"$CC" -g -O2 -Wno-everything -I"$src_" $(pkg-config --cflags $pkgs_) "$here_"/av_churn_test.c \
    $(pkg-config --static --libs $pkgs_) -lpthread -lm -o bin/av_churn_test >> "$logs_"/heavy_build.log 2>&1 \
    || { echo "ERR: heavy: av_churn_test does not compile" ; exit 1 ; }
echo "compiled OK"

cd "$work_"/run || exit 1
result_=0

echo ""
echo "#########################"
echo "  heavy: record a session of 2 clients (input for e2e_fuzz_test)"
echo "#########################"

e2e_seed_=tools/toktok-fuzzer/corpus/e2e_fuzz_test/bootstrap.dat
timeout -k 1 600 ../bin/protodump > "$logs_"/heavy_protodump.log 2>&1
if [ $? -ne 0 ] || [ ! -s "$e2e_seed_" ]; then
    echo "ERR: heavy: protodump failed, e2e_fuzz_test and protodump_reduce are skipped"
    result_=1
    have_e2e_=0
else
    echo "recorded OK"
    have_e2e_=1
fi

echo ""
echo "#########################"
echo "  heavy: $secs_ seconds for each job, $numcpus_ jobs at once"
echo "#########################"

save_=""
if [ -e "$src_"/auto_tests/data/save.tox ]; then
    save_="$src_"/auto_tests/data/save.tox
fi

# one job per line: <name> <command ...>
f_="-time $secs_"
{
echo "toxsave.1 ../bin/toxsave_harness -seed 1 $f_ -maxlen 8192 -cur cur/toxsave.1.bin $save_"
echo "toxsave.2 ../bin/toxsave_harness -seed 2 $f_ -maxlen 16384 -cur cur/toxsave.2.bin $save_"
echo "toxsave.3 ../bin/toxsave_harness -seed 3 $f_ -maxlen 8192 -cur cur/toxsave.3.bin"
echo "bootstrap.1 ../bin/bootstrap_harness -seed 1 $f_ -maxlen 2048 -cur cur/bootstrap.1.bin"
echo "bootstrap.2 ../bin/bootstrap_harness -seed 2 $f_ -maxlen 16384 -cur cur/bootstrap.2.bin"
echo "dht.1 ../bin/DHT_fuzz_test -seed 1 $f_ -maxlen 2048 -cur cur/dht.1.bin"
echo "group_announce.1 ../bin/group_announce_fuzz_test -seed 1 $f_ -maxlen 2048 -cur cur/group_announce.1.bin"
echo "group_moderation.1 ../bin/group_moderation_fuzz_test -seed 1 $f_ -maxlen 4096 -cur cur/group_moderation.1.bin"
echo "tox_events.1 ../bin/tox_events_fuzz_test -seed 1 $f_ -maxlen 4096 -cur cur/tox_events.1.bin"
if [ $have_e2e_ -eq 1 ]; then
echo "e2e.1 ../bin/e2e_fuzz_test -seed 1 $f_ -maxlen 60000 -cur cur/e2e.1.bin $e2e_seed_"
echo "e2e.2 ../bin/e2e_fuzz_test -seed 2 $f_ -maxlen 120000 -cur cur/e2e.2.bin $e2e_seed_"
echo "reduce.1 ../bin/protodump_reduce -seed 1 $f_ -maxlen 60000 -cur cur/reduce.1.bin $e2e_seed_"
fi
echo "chaos.1 ../bin/chaos_net_test -seed 1 $f_ -ppm 20000 -port 40000"
echo "chaos.2 ../bin/chaos_net_test -seed 2 $f_ -ppm 100000 -n 6 -port 40200"
echo "chaos.3 ../bin/chaos_net_test -seed 3 $f_ -ppm 50000 -threads -port 40400"
echo "chaos.4 ../bin/chaos_net_test -seed 4 $f_ -ppm 300000 -port 40600"
echo "av_churn.1 ../bin/av_churn_test -seed 1 $f_ -port 41000"
echo "av_churn.2 ../bin/av_churn_test -seed 2 $f_ -port 41200"
} > jobs.txt

run_job() {
    name_="$1"
    shift
    timeout -k 5 $((secs_ + 120)) "$@" > "$logs_"/heavy_"$name_".log 2>&1
    rc_=$?
    if [ $rc_ -ne 0 ]; then
        echo "ERR: $name_ exit code $rc_"
        if [ -e cur/"$name_".bin ]; then
            cp cur/"$name_".bin "$logs_"/heavy_crash_"$name_".bin
        fi
        cp badsave-*.tox "$logs_"/ 2>/dev/null
        echo "$name_" >> failed.txt
    else
        echo "OK : $name_ : $(tail -n 1 "$logs_"/heavy_"$name_".log | cut -c1-110)"
    fi
}
export -f run_job
export logs_ secs_

rm -f failed.txt
xargs -P "$numcpus_" -L 1 bash -c 'run_job "$0" "$@"' < jobs.txt

if [ -e failed.txt ]; then
    echo ""
    echo "ERR: heavy: failed jobs:"
    cat failed.txt
    result_=1
fi

exit $result_
