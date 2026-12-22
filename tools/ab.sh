# Temporary: A = base branch, B = this branch, C = this branch without the H.265 probe.
set -e
git worktree add ../A c88eb6cece46544923967d9650b2049578ae1697
git worktree add ../B 9d007beee5ea0754242002f29adaedda3e8adfb1
git worktree add ../C 9d007beee5ea0754242002f29adaedda3e8adfb1
sed -i 's/(h264::hevcDecodeSupport() == h264::HevcSupport::Ok ? uint32_t(proto::CAP_HEVC) : 0u) | //' ../C/src/client.cpp
for v in A B C; do
  sed -i 's/^    run(0, true, 47921);//' ../$v/tests/test_sharp.cpp
  (cd ../$v && make -j4 tests/test_sharp.exe >build.log 2>&1) || { tail -20 ../$v/build.log; exit 1; }
done
for i in 1 2 3 4 5; do
  for v in A B C; do
    echo "AB $v $(../$v/tests/test_sharp.exe | grep latencia | grep pan | sed 's/ *\(pan[^:]*\):.*fps, \(.*\) Mbps, latencia maxima \(.*\) ms/\1=\3@\2/' | tr '\r\n' '  ')"
  done
done
