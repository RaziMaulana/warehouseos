/* WarehouseOS - autentikasi pengguna & kontrol hak akses (RBAC sederhana).
 *
 * Tiga peran: GUEST (hanya baca), STAFF (operasional), ADMIN (penuh).
 * Kata sandi disimpan sebagai hash FNV-1a (bukan teks asli).
 * Izin berkas (pemilik/lainnya, baca/tulis) ditegakkan oleh fs_access(). */
#include "kernel.h"

typedef struct { const char *name; uint32_t hash; int role; } user_t;

/* uid = indeks + 1 (uid 0 = kernel/sistem) */
static const user_t users[] = {
    { "admin", 2894749979U, ROLE_ADMIN },
    { "staff", 2888431908U, ROLE_STAFF },
    { "guest", 2896931986U, ROLE_GUEST },
};
#define NUSERS 3

static int cur = 2;                                    /* boot sebagai guest */
static uint32_t n_allowed, n_denied;

static uint32_t hash_pw(const char *s) {
    uint32_t h = 2166136261u;
    for (const char *p = "wos:"; *p; p++) { h ^= (uint8_t)*p; h *= 16777619u; }
    for (; *s; s++) { h ^= (uint8_t)*s; h *= 16777619u; }
    return h;
}

const char *auth_role_name(int r) { return r == ROLE_ADMIN ? "ADMIN" : r == ROLE_STAFF ? "STAFF" : "GUEST"; }

int auth_login(const char *user, const char *pass) {
    for (int i = 0; i < NUSERS; i++)
        if (!strcmp(users[i].name, user)) {
            if (users[i].hash != hash_pw(pass)) return -1;
            cur = i;
            return 0;
        }
    return -1;
}
void        auth_logout(void)    { cur = 2; }
int         auth_uid(void)       { return cur + 1; }
const char *auth_name(void)      { return users[cur].name; }
int         auth_role(void)      { return users[cur].role; }
int         auth_is_admin(void)  { return users[cur].role == ROLE_ADMIN; }

int auth_uid_of(const char *name) {
    for (int i = 0; i < NUSERS; i++) if (!strcmp(users[i].name, name)) return i + 1;
    return 0;
}
int auth_role_of_uid(int uid)           { return (uid >= 1 && uid <= NUSERS) ? users[uid - 1].role : ROLE_GUEST; }
const char *auth_name_of_uid(int uid)   { return (uid >= 1 && uid <= NUSERS) ? users[uid - 1].name : "kernel"; }

/* kebijakan: peran minimum untuk tiap aksi */
static const struct { const char *name; int min; } policy[A_COUNT] = {
    [A_READ_INV]     = { "membaca inventaris",              ROLE_GUEST },
    [A_ITEM_WRITE]   = { "item add / item edit",            ROLE_STAFF },
    [A_STOCK_MOVE]   = { "stock in / stock out",            ROLE_STAFF },
    [A_ITEM_DELETE]  = { "item delete",                     ROLE_ADMIN },
    [A_STOCK_ADJUST] = { "stock adjust",                    ROLE_ADMIN },
    [A_AUDIT_CONFIG] = { "konfigurasi Auto-Auditor",        ROLE_ADMIN },
    [A_STRESS]       = { "stress_stock",                    ROLE_ADMIN },
    [A_FILE_CREATE]  = { "membuat/mengubah berkas",         ROLE_STAFF },
};

int auth_role_allows(int role, int action) { return role >= policy[action].min; }
const char *auth_action_name(int action)   { return policy[action].name; }

int auth_require(int action) {
    if (auth_role_allows(auth_role(), action)) { n_allowed++; return 1; }
    n_denied++;
    kprintf_c(C_RED, "AKSES DITOLAK: '%s' memerlukan peran %s (Anda: %s sebagai %s). Gunakan: login <user> <sandi>\n",
              policy[action].name, auth_role_name(policy[action].min), auth_name(), auth_role_name(auth_role()));
    return 0;
}

void auth_stats(uint32_t *a, uint32_t *d) { *a = n_allowed; *d = n_denied; }
