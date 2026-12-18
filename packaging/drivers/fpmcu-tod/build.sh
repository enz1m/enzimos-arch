set -eu
cc -std=gnu11 -Wall -Wextra -Wno-unused-parameter -fPIC -shared \
  ${CFLAGS:-} ${LDFLAGS:-} -Wl,-z,defs -o libfprint-2-tod-1-fpmcu.so fpmcu.c \
  $(pkg-config --cflags --libs libfprint-2-tod-1 gusb libcrypto) -lfprint-2
