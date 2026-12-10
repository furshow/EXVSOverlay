// Test of the connection bar's names: the card server's answer ("a.b.c.d port name" per line) as cache entries.
//   build: py -m ziglang c++ -target x86_64-windows-gnu -O2 -std=c++17 -Isrc -o build/nn_test.exe test/nn_test.cpp src/netreport.cpp -lws2_32 -lwinhttp
#include <winsock2.h>
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include "netreport.h"
const char *ov_cfg_dir(void) { return ".\\"; }
void ov_log(const char *, ...) {}
static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)
int main() {
    NnName n[8];
    int k = nn_parse("181.47.21.222 48002 Amuro\n203.0.113.9 48002 \r\n10.0.0.1 41007 Char Aznable  \r\njunk\n1.2.3.4 0 Zero\n", n, 8);
    CHECK(k == 3);
    CHECK(n[0].ip == (181u | 47u << 8 | 21u << 16 | 222u << 24) && n[0].port == htons(48002) && !strcmp(n[0].name, "Amuro"));
    CHECK(n[1].port == htons(48002) && n[1].name[0] == 0);
    CHECK(n[2].port == htons(41007) && !strcmp(n[2].name, "Char Aznable"));
    // a long UTF-8 name is cut on a character start, control bytes dropped
    char body[200]; strcpy(body, "1.1.1.1 1 ");
    for (int i = 0; i < 20; i++) strcat(body, "\xE3\x82\xA2");      // 20 x katakana A (3 bytes)
    k = nn_parse(body, n, 8);
    CHECK(k == 1 && strlen(n[0].name) == 45);
    k = nn_parse("1.1.1.1 1 a\tb\n", n, 8);
    CHECK(k == 1 && !strcmp(n[0].name, "ab"));
    CHECK(nn_parse("", n, 8) == 0);
    // nothing asked: nothing known
    char who[48]; CHECK(!nn_name(1, 1, who, sizeof(who)));
    printf(fails ? "%d FAILED\n" : "ALL PASS\n", fails);
    return fails != 0;
}
