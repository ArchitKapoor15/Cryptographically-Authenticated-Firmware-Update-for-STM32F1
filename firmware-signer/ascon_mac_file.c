#include <stdio.h>
#include <stdlib.h>

#include "api.h"
#include "crypto_auth.h"

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

int main(int argc, char **argv) {
  unsigned char key[CRYPTO_KEYBYTES];
  unsigned char tag[CRYPTO_BYTES];
  unsigned char *message;
  unsigned int byte;
  unsigned long long message_length;
  int i;

  if (argc != 3) return EXIT_FAILURE;
#ifdef _WIN32
  _setmode(0, _O_BINARY);
#endif
  message_length = strtoull(argv[2], NULL, 10);
  for (i = 0; i < CRYPTO_KEYBYTES; ++i) {
    if (sscanf(argv[1] + 2 * i, "%2x", &byte) != 1) return EXIT_FAILURE;
    key[i] = (unsigned char)byte;
  }

  message = (unsigned char *)malloc(message_length ? (size_t)message_length : 1);
  if (message == NULL) return EXIT_FAILURE;
  if (fread(message, 1, (size_t)message_length, stdin) != message_length) {
    free(message);
    return EXIT_FAILURE;
  }
  if (crypto_auth(tag, message, message_length, key) != 0) {
    free(message);
    return EXIT_FAILURE;
  }
  free(message);

  for (i = 0; i < CRYPTO_BYTES; ++i) printf("%02X", tag[i]);
  putchar('\n');
  return EXIT_SUCCESS;
}
