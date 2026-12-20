/**
 * @file    auth.c
 * @brief   system 层：管理面登录认证，自包含 SHA-256 + 迭代 KDF + session token。
 *
 * 不依赖 mbedTLS，规避 ESP-IDF v6 中 MbedTLS 4 / PSA API 差异导致的编译失败。
 * 口令以 (salt, SHA256^10000(salt||pass)) 形式存于 NVS 命名空间 "auth_cfg"；
 * 会话表在内存里，重启即全部失效。比较使用常数时间的 constant_cmp。
 * @warning 生产环境建议改用 PSA psa_pbkdf2 或带硬件保护的密钥存储。
 */
/* 层间契约：只引入本模块依赖的头文件 */
#include "relay_system.h"
#include "auth.h"
#include "config_store.h"
#include "nvs.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_log.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

static const char *TAG = "auth";

/* ------------------------- 紧凑 SHA-256 实现 -------------------------
 * 仅处理完整 64 字节块 + 一次补齐，满足 KDF 与口令摘要的定长输入需求。
 * ------------------------------------------------------------------- */
/* ------------------------- 紧凑 SHA-256 实现 ------------------------- */
static const uint32_t K64[64] = {
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
    0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
    0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
    0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
    0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
    0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
    0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2
};
#define ROR(x,n) (((x) >> (n)) | ((x) << (32-(n))))

/** @brief SHA-256 单块压缩函数（64 轮，FIPS 180-4 常量表 K64） */
static void sha256_compress(uint32_t s[8], const uint8_t b[64])
{
    uint32_t w[64], a,b2,c,d,e,f,g,h,t1,t2;
    for (int i = 0; i < 16; i++)
        w[i] = ((uint32_t)b[i*4]<<24)|((uint32_t)b[i*4+1]<<16)|((uint32_t)b[i*4+2]<<8)|b[i*4+3];
    for (int i = 16; i < 64; i++) {
        uint32_t x = w[i-15], y = w[i-2];
        uint32_t s0 = ROR(x,7)^ROR(x,18)^(x>>3);
        uint32_t s1 = ROR(y,17)^ROR(y,19)^(y>>10);
        w[i] = w[i-16] + s0 + w[i-7] + s1;
    }
    a=s[0]; b2=s[1]; c=s[2]; d=s[3]; e=s[4]; f=s[5]; g=s[6]; h=s[7];
    for (int i = 0; i < 64; i++) {
        uint32_t S1 = ROR(e,6)^ROR(e,11)^ROR(e,25);
        uint32_t ch = (e&f)^((~e)&g);
        t1 = h + S1 + ch + K64[i] + w[i];
        uint32_t S0 = ROR(a,2)^ROR(a,13)^ROR(a,22);
        uint32_t mj = (a&b2)^(a&c)^(b2&c);
        t2 = S0 + mj;
        h=g; g=f; f=e; e=d+t1; d=c; c=b2; b2=a; a=t1+t2;
    }
    s[0]+=a; s[1]+=b2; s[2]+=c; s[3]+=d; s[4]+=e; s[5]+=f; s[6]+=g; s[7]+=h;
}

/** @brief 计算任意长度数据的 SHA-256 摘要，含 0x80 填充与 64 位长度后缀 */
static void sha256(const uint8_t *data, size_t len, uint8_t out[32])
{
    uint32_t s[8] = {0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,
                     0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19};
    size_t blocks = len / 64;
    for (size_t i = 0; i < blocks; i++) sha256_compress(s, data + i*64);
    uint8_t tail[128] = {0};
    size_t rem = len % 64;
    memcpy(tail, data + blocks*64, rem);
    tail[rem] = 0x80;
    uint64_t bits = (uint64_t)len * 8;
    size_t pad = (rem < 56) ? 64 : 128;
    for (int i = 0; i < 8; i++) tail[pad-1-i] = (uint8_t)(bits >> (8*i));
    sha256_compress(s, tail);
    if (pad == 128) sha256_compress(s, tail + 64);
    for (int i = 0; i < 8; i++) {
        out[i*4]   = (uint8_t)(s[i]>>24); out[i*4+1] = (uint8_t)(s[i]>>16);
        out[i*4+2] = (uint8_t)(s[i]>>8);  out[i*4+3] = (uint8_t)s[i];
    }
}

/**
 * @brief 口令派生：SHA256(salt||pass) 后对摘要再迭代 RELAY_KDF_ROUNDS-1 次。
 * @note  用迭代哈希替代完整 PBKDF2-HMAC，换取零外部依赖；口令截断至 127 字节。
 */
static void kdf(const uint8_t salt[16], const char *pass, uint8_t out[32])
{
    uint8_t buf[16 + 128], cur[32], tmp[32];
    size_t pl = strlen(pass);
    if (pl > 127) pl = 127;
    memcpy(buf, salt, 16);
    memcpy(buf + 16, pass, pl);
    sha256(buf, 16 + pl, cur);
    for (int i = 1; i < RELAY_KDF_ROUNDS; i++) {
        sha256(cur, 32, tmp);
        memcpy(cur, tmp, 32);
    }
    memcpy(out, cur, 32);
}

/* ------------------------- 状态 ------------------------- */
/** 会话表条目：hex token 与过期时刻（毫秒） */
typedef struct { char tok[RELAY_TOKEN_BYTES*2+1]; int64_t exp_ms; } session_t;
static session_t  s_sessions[RELAY_SESSIONS];
static uint8_t    s_hash[32], s_salt[16];
static nvs_handle_t s_nvs;
static int        s_fail;
static int64_t    s_lock_until;
static bool       s_logged_in;

static int64_t now_ms(void) { return esp_timer_get_time() / 1000; }

/** @brief 常数时间比较，返回 0 表示相等，缓解时序侧信道 */
static int constant_cmp(const uint8_t *a, const uint8_t *b, size_t n)
{
    uint8_t diff = 0;
    for (size_t i = 0; i < n; i++) diff |= (uint8_t)(a[i] ^ b[i]);
    return diff;
}

/**
 * @brief 打开认证命名空间；首次启动随机生成 salt 并写入默认口令 hash。
 * @note  同时置 must_change=true，强制用户首次登录后修改 admin123。
 */
esp_err_t auth_init(void)
{
    ESP_ERROR_CHECK(nvs_open("auth_cfg", NVS_READWRITE, &s_nvs));
    size_t lh = sizeof(s_hash), ls = sizeof(s_salt);
    if (nvs_get_blob(s_nvs, "hash", s_hash, &lh) != ESP_OK ||
        nvs_get_blob(s_nvs, "salt", s_salt, &ls) != ESP_OK) {
        ESP_LOGW(TAG, "首次启动，生成默认凭据 salt/hash");
        for (int i = 0; i < 16; i += 4) {
            uint32_t r = esp_random();
            memcpy(s_salt + i, &r, 4);
        }
        kdf(s_salt, RELAY_DEFAULT_PASS, s_hash);
        nvs_set_blob(s_nvs, "salt", s_salt, sizeof(s_salt));
        nvs_set_blob(s_nvs, "hash", s_hash, sizeof(s_hash));
        nvs_commit(s_nvs);
        config_set_must_change_from_auth(true);
    }
    return ESP_OK;
}

/**
 * @brief 校验凭据并签发 32 字节随机 token（hex 输出）。
 * @note  失败 5 次锁定 60 秒；会话表满时淘汰过期时间最早的槽位；
 *        成功会置 s_logged_in，作为静态 IP 安全网 boot guard 的判定依据。
 */
esp_err_t auth_login(const char *user, const char *pass, char *token, size_t len)
{
    if (now_ms() < s_lock_until) return ESP_ERR_TIMEOUT;
    if (!user || !pass) return ESP_ERR_INVALID_ARG;
    uint8_t calc[32];
    kdf(s_salt, pass, calc);
    if (strcmp(user, config_get()->auth.user) != 0 || constant_cmp(calc, s_hash, 32) != 0) {
        if (++s_fail >= 5) { s_lock_until = now_ms() + 60000; s_fail = 0; }
        return ESP_ERR_NOT_FOUND;
    }
    s_fail = 0;
    uint8_t raw[RELAY_TOKEN_BYTES];
    for (int i = 0; i < RELAY_TOKEN_BYTES; i += 4) {
        uint32_t r = esp_random();
        memcpy(raw + i, &r, 4);
    }
    if (len < RELAY_TOKEN_BYTES*2+1) return ESP_ERR_INVALID_SIZE;
    for (int i = 0; i < RELAY_TOKEN_BYTES; i++) snprintf(token + i*2, 3, "%02x", raw[i]);
    int slot = 0; int64_t oldest = INT64_MAX;
    for (int i = 0; i < RELAY_SESSIONS; i++) {
        if (!s_sessions[i].tok[0]) { slot = i; break; }
        if (s_sessions[i].exp_ms < oldest) { oldest = s_sessions[i].exp_ms; slot = i; }
    }
    strncpy(s_sessions[slot].tok, token, sizeof(s_sessions[slot].tok) - 1);
    s_sessions[slot].exp_ms = now_ms() + (int64_t)config_get()->auth.token_ttl * 1000;
    s_logged_in = true;   /* boot guard 判定依据 */
    return ESP_OK;
}

/** @brief 线性查找会话表并校验过期时间（表仅 4 项，无需哈希） */
bool auth_check_token(const char *token)
{
    if (!token || !token[0]) return false;
    for (int i = 0; i < RELAY_SESSIONS; i++)
        if (s_sessions[i].tok[0] && s_sessions[i].exp_ms > now_ms() &&
            strcmp(s_sessions[i].tok, token) == 0) return true;
    return false;
}

/** @brief 清空匹配 token 的槽位 */
void auth_logout(const char *token)
{
    if (!token) return;
    for (int i = 0; i < RELAY_SESSIONS; i++)
        if (strcmp(s_sessions[i].tok, token) == 0) s_sessions[i].tok[0] = 0;
}

/**
 * @brief 校验旧口令 → 换新 salt 与 hash → 清空全部会话 → 取消 must_change。
 * @note  清空会话意味着调用方需要重新登录。
 */
esp_err_t auth_change_password(const char *oldp, const char *newp)
{
    if (!oldp || !newp || strlen(newp) < 6 || strlen(newp) > 63) return ESP_ERR_INVALID_ARG;
    uint8_t calc[32];
    kdf(s_salt, oldp, calc);
    if (constant_cmp(calc, s_hash, 32) != 0) return ESP_ERR_NOT_FOUND;
    for (int i = 0; i < 16; i += 4) { uint32_t r = esp_random(); memcpy(s_salt + i, &r, 4); }
    kdf(s_salt, newp, s_hash);
    nvs_set_blob(s_nvs, "salt", s_salt, sizeof(s_salt));
    nvs_set_blob(s_nvs, "hash", s_hash, sizeof(s_hash));
    nvs_commit(s_nvs);
    memset(s_sessions, 0, sizeof(s_sessions));
    return config_set_must_change_from_auth(false);
}

bool auth_must_change(void)       { return config_get()->auth.must_change; }
bool auth_had_successful_login(void) { return s_logged_in; }
void auth_note_success_login(void)   { s_logged_in = true; }

/** @brief 恢复出厂时清空会话并擦除整个认证命名空间 */
esp_err_t auth_reset(void)
{
    memset(s_sessions, 0, sizeof(s_sessions));
    esp_err_t e = nvs_erase_all(s_nvs);
    if (e == ESP_OK) e = nvs_commit(s_nvs);
    return e;
}
