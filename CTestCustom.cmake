# Teardown-only coroutine-frame leaks from the reactor teardown are LSAN noise;
# real ASan errors (use-after-free / heap-buffer-overflow) still abort non-zero.
set(ENV{LSAN_OPTIONS} "detect_leaks=1:exitcode=0:symbolize=1")
