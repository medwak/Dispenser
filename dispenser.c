/*
 * Liquid Dispenser (water, milk, oil) with M-Pesa payment
 *
 * Simulation build (no internet or keys needed):
 *     gcc -std=c11 -Wall -Wextra dispenser.c -o dispenser
 *
 * Real Daraja STK Push build (needs libcurl):
 *     gcc -std=c11 -Wall -Wextra -DUSE_DARAJA dispenser.c -o dispenser -lcurl
 *
 * Environment variables for the Daraja build:
 *     MPESA_KEY, MPESA_SECRET, MPESA_PASSKEY   (required)
 *     MPESA_SHORTCODE      (default 174379, the sandbox paybill)
 *     MPESA_CALLBACK_URL   (an https URL you control)
 *     MPESA_BASE_URL       (default https://sandbox.safaricom.co.ke)
 *
 * Admin PIN: set DISPENSER_ADMIN_PIN (default 1234).
 *
 * Money is held in whole shillings or cents and volume in millilitres,
 * so there are no floating point rounding errors in payments or stock.
 */

#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#include <windows.h>
static void sleep_ms(int ms) { Sleep(ms); }
#else
static void sleep_ms(int ms)
{
    struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}
#endif

#define NUM_TANKS   3
#define STATE_FILE  "dispenser_state.txt"
#define LOG_FILE    "transactions.csv"
#define MIN_ML      50L
#define MAX_KES     150000L

typedef struct {
    const char *name;
    long capacity_ml;
    long level_ml;
    long price_cents;     /* per litre */
    long sold_ml;
    long revenue_kes;
} Tank;

static Tank tanks[NUM_TANKS] = {
    /* name          capacity  level    price/L */
    { "Water",        100000, 100000,    500, 0, 0 },   /* KES   5 */
    { "Milk",          50000,  50000,   7000, 0, 0 },   /* KES  70 */
    { "Cooking Oil",   40000,  40000,  28000, 0, 0 },   /* KES 280 */
};

typedef enum { PAY_OK, PAY_FAILED, PAY_UNKNOWN } PayStatus;

/* ---------------- input helpers ---------------- */

static void read_line(const char *prompt, char *buf, size_t size)
{
    printf("%s", prompt);
    fflush(stdout);
    if (!fgets(buf, (int)size, stdin)) {
        printf("\nInput closed. Goodbye.\n");
        exit(0);
    }
    if (!strchr(buf, '\n')) {            /* discard the rest of a long line */
        int c;
        while ((c = getchar()) != '\n' && c != EOF) { }
    }
    buf[strcspn(buf, "\r\n")] = '\0';
}

/* Returns the number typed, or -1 if it is not a valid positive number. */
static double read_number(const char *prompt)
{
    char buf[64], *end;
    read_line(prompt, buf, sizeof buf);
    double v = strtod(buf, &end);
    if (end == buf || *end != '\0' || !(v >= 0 && v <= 1e7))
        return -1;
    return v;
}

/* Accepts 07.., 01.., 2547.., +2547.. and writes 254XXXXXXXXX. */
static int normalise_phone(const char *in, char out[13])
{
    char d[16];
    size_t n = 0;

    if (*in == '+') in++;
    for (; *in; in++) {
        if (*in == ' ') continue;
        if (!isdigit((unsigned char)*in) || n >= sizeof d - 1) return 0;
        d[n++] = *in;
    }
    d[n] = '\0';

    if (n == 10 && d[0] == '0' && (d[1] == '7' || d[1] == '1'))
        snprintf(out, 13, "254%.9s", d + 1);
    else if (n == 12 && !strncmp(d, "254", 3) && (d[3] == '7' || d[3] == '1'))
        snprintf(out, 13, "%.12s", d);
    else
        return 0;
    return 1;
}

/* ---------------- storage ---------------- */

static void save_state(void)
{
    FILE *f = fopen(STATE_FILE ".tmp", "w");
    if (!f) { perror("save"); return; }
    for (int i = 0; i < NUM_TANKS; i++)
        fprintf(f, "%ld %ld %ld %ld\n", tanks[i].level_ml, tanks[i].price_cents,
                tanks[i].sold_ml, tanks[i].revenue_kes);
    if (fclose(f) != 0) { perror("save"); return; }
    remove(STATE_FILE);                  /* Windows cannot rename over a file */
    if (rename(STATE_FILE ".tmp", STATE_FILE) != 0) perror("save");
}

static void load_state(void)
{
    FILE *f = fopen(STATE_FILE, "r");
    if (!f) return;
    for (int i = 0; i < NUM_TANKS; i++) {
        long level, price, sold, rev;
        if (fscanf(f, "%ld %ld %ld %ld", &level, &price, &sold, &rev) != 4) break;
        if (level < 0 || level > tanks[i].capacity_ml || price <= 0) continue;
        tanks[i].level_ml = level;
        tanks[i].price_cents = price;
        tanks[i].sold_ml = sold;
        tanks[i].revenue_kes = rev;
    }
    fclose(f);
}

static void log_txn(const char *liquid, long ml, long kes, const char *phone,
                    const char *ref, const char *status)
{
    FILE *f = fopen(LOG_FILE, "a");
    if (!f) { perror("log"); return; }
    char when[32];
    time_t now = time(NULL);
    strftime(when, sizeof when, "%Y-%m-%d %H:%M:%S", localtime(&now));
    fprintf(f, "%s,%s,%ld,%ld,%s,%s,%s\n", when, liquid, ml, kes, phone, ref, status);
    fclose(f);
}

/* ---------------- M-Pesa ---------------- */

#ifndef USE_DARAJA

static PayStatus mpesa_pay(const char *phone, long kes, char *ref, size_t refsz)
{
    char ans[8];

    printf("\n[SIMULATION] STK push of KES %ld sent to %s\n", kes, phone);
    read_line("[SIMULATION] Did the customer approve? (y/n): ", ans, sizeof ans);
    if (ans[0] != 'y' && ans[0] != 'Y') {
        snprintf(ref, refsz, "SIM-CANCELLED");
        return PAY_FAILED;
    }
    snprintf(ref, refsz, "SIM%ld", (long)time(NULL));
    return PAY_OK;
}

#else  /* real Daraja STK push */

#include <curl/curl.h>

typedef struct { char data[4096]; size_t len; } Response;

static size_t on_data(char *ptr, size_t size, size_t nmemb, void *userdata)
{
    Response *r = userdata;
    size_t n = size * nmemb;
    size_t room = sizeof r->data - 1 - r->len;
    size_t take = n < room ? n : room;
    memcpy(r->data + r->len, ptr, take);
    r->len += take;
    r->data[r->len] = '\0';
    return n;
}

static const char *env_or(const char *name, const char *fallback)
{
    const char *v = getenv(name);
    return (v && *v) ? v : fallback;
}

/* Minimal reader for flat Daraja replies. */
static int json_get(const char *json, const char *key, char *out, size_t size)
{
    char pat[64];
    snprintf(pat, sizeof pat, "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p) return 0;
    p += strlen(pat);
    while (isspace((unsigned char)*p) || *p == ':') p++;
    int quoted = (*p == '"');
    if (quoted) p++;
    size_t n = 0;
    while (*p && n + 1 < size && (quoted ? *p != '"' : (*p != ',' && *p != '}')))
        out[n++] = *p++;
    out[n] = '\0';
    return n > 0;
}

static void base64(const char *in, char *out)
{
    static const char t[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t len = strlen(in);
    for (size_t i = 0; i < len; i += 3) {
        unsigned v = (unsigned char)in[i] << 16;
        if (i + 1 < len) v |= (unsigned char)in[i + 1] << 8;
        if (i + 2 < len) v |= (unsigned char)in[i + 2];
        *out++ = t[(v >> 18) & 63];
        *out++ = t[(v >> 12) & 63];
        *out++ = i + 1 < len ? t[(v >> 6) & 63] : '=';
        *out++ = i + 2 < len ? t[v & 63] : '=';
    }
    *out = '\0';
}

/* GET when body is NULL (uses basic auth), otherwise POST with bearer token. */
static int http_call(const char *url, const char *userpwd, const char *token,
                     const char *body, Response *res)
{
    CURL *c = curl_easy_init();
    if (!c) return 0;
    struct curl_slist *h = NULL;
    char auth[512];

    res->len = 0;
    res->data[0] = '\0';
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, on_data);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, res);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 30L);
    if (userpwd) curl_easy_setopt(c, CURLOPT_USERPWD, userpwd);
    if (token) {
        snprintf(auth, sizeof auth, "Authorization: Bearer %s", token);
        h = curl_slist_append(h, auth);
    }
    if (body) {
        h = curl_slist_append(h, "Content-Type: application/json");
        curl_easy_setopt(c, CURLOPT_POSTFIELDS, body);
    }
    if (h) curl_easy_setopt(c, CURLOPT_HTTPHEADER, h);

    CURLcode rc = curl_easy_perform(c);
    if (rc != CURLE_OK) printf("Network error: %s\n", curl_easy_strerror(rc));
    curl_slist_free_all(h);
    curl_easy_cleanup(c);
    return rc == CURLE_OK;
}

static PayStatus mpesa_pay(const char *phone, long kes, char *ref, size_t refsz)
{
    const char *key = env_or("MPESA_KEY", NULL);
    const char *secret = env_or("MPESA_SECRET", NULL);
    const char *passkey = env_or("MPESA_PASSKEY", NULL);
    const char *shortcode = env_or("MPESA_SHORTCODE", "174379");
    const char *callback = env_or("MPESA_CALLBACK_URL", "https://example.com/callback");
    const char *base = env_or("MPESA_BASE_URL", "https://sandbox.safaricom.co.ke");
    char url[256], userpwd[256], token[256], raw[256], password[360];
    char stamp[16], body[1536], checkout[128], code[16];
    Response res;

    snprintf(ref, refsz, "NOT-SENT");
    if (!key || !secret || !passkey) {
        printf("Set MPESA_KEY, MPESA_SECRET and MPESA_PASSKEY first.\n");
        return PAY_FAILED;
    }

    /* 1. access token */
    snprintf(url, sizeof url, "%s/oauth/v1/generate?grant_type=client_credentials", base);
    snprintf(userpwd, sizeof userpwd, "%s:%s", key, secret);
    if (!http_call(url, userpwd, NULL, NULL, &res) ||
        !json_get(res.data, "access_token", token, sizeof token)) {
        printf("Could not get an access token. %s\n", res.data);
        return PAY_FAILED;
    }

    /* 2. STK push. Daraja timestamps are East Africa Time (UTC+3). */
    time_t eat = time(NULL) + 3 * 3600;
    strftime(stamp, sizeof stamp, "%Y%m%d%H%M%S", gmtime(&eat));
    snprintf(raw, sizeof raw, "%s%s%s", shortcode, passkey, stamp);
    base64(raw, password);

    snprintf(body, sizeof body,
        "{\"BusinessShortCode\":\"%s\",\"Password\":\"%s\",\"Timestamp\":\"%s\","
        "\"TransactionType\":\"CustomerPayBillOnline\",\"Amount\":%ld,"
        "\"PartyA\":\"%s\",\"PartyB\":\"%s\",\"PhoneNumber\":\"%s\","
        "\"CallBackURL\":\"%s\",\"AccountReference\":\"DISPENSER\","
        "\"TransactionDesc\":\"Liquid\"}",
        shortcode, password, stamp, kes, phone, shortcode, phone, callback);

    snprintf(url, sizeof url, "%s/mpesa/stkpush/v1/processrequest", base);
    if (!http_call(url, NULL, token, body, &res)) {
        /* the request may have reached Safaricom */
        snprintf(ref, refsz, "NO-REPLY");
        return PAY_UNKNOWN;
    }
    if (!json_get(res.data, "CheckoutRequestID", checkout, sizeof checkout)) {
        printf("STK push rejected: %s\n", res.data);
        return PAY_FAILED;
    }
    snprintf(ref, refsz, "%s", checkout);
    printf("Check your phone and enter your M-PESA PIN there...\n");

    /* 3. poll for the result */
    snprintf(url, sizeof url, "%s/mpesa/stkpushquery/v1/query", base);
    snprintf(body, sizeof body,
        "{\"BusinessShortCode\":\"%s\",\"Password\":\"%s\",\"Timestamp\":\"%s\","
        "\"CheckoutRequestID\":\"%s\"}",
        shortcode, password, stamp, checkout);

    for (int attempt = 0; attempt < 18; attempt++) {
        sleep_ms(5000);
        if (!http_call(url, NULL, token, body, &res)) continue;
        if (!json_get(res.data, "ResultCode", code, sizeof code)) continue;
        if (!strcmp(code, "4999")) continue;          /* still processing */
        if (!strcmp(code, "0")) return PAY_OK;
        char desc[160] = "";
        json_get(res.data, "ResultDesc", desc, sizeof desc);
        printf("Payment failed (%s): %s\n", code, desc);
        return PAY_FAILED;
    }
    return PAY_UNKNOWN;
}

#endif

/* ---------------- dispensing ---------------- */

/*
 * Hardware hook. On a real machine, open the solenoid valve or start the pump
 * here and count flow sensor pulses until the target volume is reached.
 */
static void dispense(const Tank *t, long ml)
{
    printf("\nDispensing %s. Place your container...\n", t->name);
    for (int step = 1; step <= 20; step++) {
        printf("\r[%-20.*s] %3d%%  %.2f L", step, "####################",
               step * 5, (double)ml * step / 20 / 1000.0);
        fflush(stdout);
        sleep_ms(100);
    }
    printf("\nDone.\n");
}

static void show_menu(void)
{
    printf("\n========= LIQUID DISPENSER =========\n");
    for (int i = 0; i < NUM_TANKS; i++)
        printf("%d. %-12s KES %7.2f/L   %7.2f L left\n", i + 1, tanks[i].name,
               tanks[i].price_cents / 100.0, tanks[i].level_ml / 1000.0);
    printf("9. Admin\n0. Exit\n");
}

static void buy(Tank *t)
{
    long ml = 0, kes = 0;

    if (t->level_ml < MIN_ML) {
        printf("Sorry, %s is out of stock.\n", t->name);
        return;
    }

    printf("\n1. Buy by amount (KES)\n2. Buy by volume (litres)\n");
    int mode = (int)read_number("Choice: ");

    if (mode == 1) {
        double v = read_number("Amount in KES (whole shillings): ");
        if (v < 1 || v > MAX_KES || v != (long)v) { printf("Invalid amount.\n"); return; }
        kes = (long)v;
        ml = (long)((long long)kes * 100000 / t->price_cents);       /* round down */
    } else if (mode == 2) {
        double v = read_number("Litres (e.g. 1.5): ");
        if (v <= 0 || v * 1000 > t->capacity_ml) { printf("Invalid volume.\n"); return; }
        ml = (long)(v * 1000 + 0.5);
        /* M-Pesa takes whole shillings, so round up */
        kes = (long)(((long long)ml * t->price_cents + 99999) / 100000);
    } else {
        printf("Invalid choice.\n");
        return;
    }

    if (ml < MIN_ML)      { printf("Minimum is %ld ml.\n", MIN_ML); return; }
    if (ml > t->level_ml) { printf("Only %.2f L available.\n", t->level_ml / 1000.0); return; }
    if (kes < 1 || kes > MAX_KES) { printf("Amount outside M-PESA limits.\n"); return; }

    printf("\nOrder: %.3f L of %s = KES %ld\n", ml / 1000.0, t->name, kes);

    char input[32], phone[13], ref[128];
    read_line("M-PESA phone number (0 to cancel): ", input, sizeof input);
    if (!strcmp(input, "0")) return;
    if (!normalise_phone(input, phone)) { printf("Invalid phone number.\n"); return; }

    PayStatus status = mpesa_pay(phone, kes, ref, sizeof ref);

    if (status == PAY_FAILED) {
        printf("Payment not completed. Nothing dispensed.\n");
        log_txn(t->name, 0, kes, phone, ref, "FAILED");
        return;
    }
    if (status == PAY_UNKNOWN) {
        printf("Payment not confirmed. Nothing dispensed.\n"
               "If money was deducted, show the attendant your M-PESA message.\n");
        log_txn(t->name, 0, kes, phone, ref, "UNCONFIRMED");
        return;
    }

    printf("Payment received. Ref: %s\n", ref);
    dispense(t, ml);

    t->level_ml -= ml;
    t->sold_ml += ml;
    t->revenue_kes += kes;
    save_state();
    log_txn(t->name, ml, kes, phone, ref, "PAID");

    printf("\n------------ RECEIPT ------------\n");
    printf("Item   : %s\nVolume : %.3f L\nPaid   : KES %ld\nRef    : %s\n",
           t->name, ml / 1000.0, kes, ref);
    printf("---------------------------------\n");
}

/* ---------------- admin ---------------- */

static void admin(void)
{
    const char *pin = getenv("DISPENSER_ADMIN_PIN");
    char input[32];

    read_line("Admin PIN: ", input, sizeof input);
    if (strcmp(input, pin && *pin ? pin : "1234") != 0) {
        printf("Wrong PIN.\n");
        return;
    }

    for (;;) {
        printf("\n--- ADMIN ---\n1. Refill\n2. Change price\n3. Sales report\n0. Back\n");
        int c = (int)read_number("Choice: ");
        if (c == 0) return;

        if (c == 3) {
            long total = 0;
            for (int i = 0; i < NUM_TANKS; i++) {
                printf("%-12s sold %8.2f L   KES %8ld   stock %.2f/%.0f L\n",
                       tanks[i].name, tanks[i].sold_ml / 1000.0, tanks[i].revenue_kes,
                       tanks[i].level_ml / 1000.0, tanks[i].capacity_ml / 1000.0);
                total += tanks[i].revenue_kes;
            }
            printf("Total revenue: KES %ld\n", total);
            continue;
        }
        if (c != 1 && c != 2) { printf("Invalid choice.\n"); continue; }

        int i = (int)read_number("Tank (1=Water 2=Milk 3=Oil): ") - 1;
        if (i < 0 || i >= NUM_TANKS) { printf("Invalid tank.\n"); continue; }

        if (c == 1) {
            double l = read_number("Litres added: ");
            long room = tanks[i].capacity_ml - tanks[i].level_ml;
            if (l <= 0 || (long)(l * 1000 + 0.5) > room) {
                printf("Invalid. Space available: %.2f L\n", room / 1000.0);
                continue;
            }
            tanks[i].level_ml += (long)(l * 1000 + 0.5);
        } else {
            double p = read_number("New price per litre (KES): ");
            if (p < 0.01 || p > 100000) { printf("Invalid price.\n"); continue; }
            tanks[i].price_cents = (long)(p * 100 + 0.5);
        }
        save_state();
        printf("Updated.\n");
    }
}

int main(void)
{
#ifdef USE_DARAJA
    curl_global_init(CURL_GLOBAL_DEFAULT);
#endif
    load_state();

    for (;;) {
        show_menu();
        int c = (int)read_number("Select: ");
        if (c == 0) break;
        if (c == 9) admin();
        else if (c >= 1 && c <= NUM_TANKS) buy(&tanks[c - 1]);
        else printf("Invalid choice.\n");
    }

    save_state();
#ifdef USE_DARAJA
    curl_global_cleanup();
#endif
    return 0;
}
