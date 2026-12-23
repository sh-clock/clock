# hw_syntax_check.sh — gcc -fsyntax-only for the hardware-path files
# that the stress harness does not compile (sensors_hw.c needs IDF
# driver headers). Minimal stub headers under /tmp/hwcheck stand in
# for driver/gpio.h + driver/i2c_master.h; everything else comes from
# the repo's real headers. Not a semantics gate — a syntax gate only.
set -e
cd /tmp/s34
gcc -fsyntax-only -std=gnu11 -Wall \
  -I /tmp/hwcheck \
  -I /tmp/s34/scripts/stress_s20/fake_idf \
  -I /tmp/s34/main/include \
  main/sensors_hw.c && echo "sensors_hw.c syntax OK"
