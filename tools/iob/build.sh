cd "$(dirname "$0")/../.." || exit 1
gcc -O1 -g -w -Werror=implicit-function-declaration -static -no-pie -Wl,-Ttext-segment=0x7b000000 -o ntlayer.new ntlayer.c cmlib.o && mv ntlayer.new ntlayer && echo built
