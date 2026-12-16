/*
 * Copyright (c) 2026 The sparsebundlefs contributors. All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are met:
 *
 * 1. Redistributions of source code must retain the above copyright notice, this
 *    list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright notice,
 *    this list of conditions and the following disclaimer in the documentation
 *    and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED
 * WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
 * DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS BE LIABLE FOR
 * ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES
 * (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
 * LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND
 * ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
 * SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
*/

#include "encrcdsa.h"

#include <string.h>

#include <fstream>
#include <iterator>

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>

using namespace std;

namespace {

// CDSA constants used in the header
const uint32_t CSSM_ALGID_3DES_3KEY_EDE = 17;
const uint32_t CSSM_ALGID_AES = 0x80000001;
const uint32_t CSSM_ALGID_PKCS5_PBKDF2 = 103;
const uint32_t KEY_TYPE_PASSWORD = 1;

const size_t HEADER_SIZE = 76;          // fixed part, up to and including key_count
const size_t KEY_POINTER_SIZE = 20;     // { u32 type, u64 offset, u64 size }
const size_t PASSWORD_SLOT_SIZE = 104;  // fixed part, up to the wrapped key blob
const size_t HMAC_KEY_SIZE = 20;
const unsigned char KEY_BLOB_MAGIC[] = { 'C', 'K', 'I', 'E', 0 };

// Bounds-checked big-endian reader over the token contents
class reader
{
public:
    explicit reader(const vector<unsigned char> &data) : m_data(data) {}

    bool has(size_t offset, size_t length) const
    {
        return offset <= m_data.size() && length <= m_data.size() - offset;
    }

    uint32_t u32(size_t offset) const
    {
        const unsigned char *p = &m_data[offset];
        return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | uint32_t(p[3]);
    }

    uint64_t u64(size_t offset) const
    {
        return uint64_t(u32(offset)) << 32 | u32(offset + 4);
    }

    vector<unsigned char> bytes(size_t offset, size_t length) const
    {
        return vector<unsigned char>(m_data.begin() + offset, m_data.begin() + offset + length);
    }

private:
    const vector<unsigned char> &m_data;
};

const EVP_CIPHER *aes_cbc_for_bits(uint32_t bits)
{
    switch (bits) {
    case 128: return EVP_aes_128_cbc();
    case 192: return EVP_aes_192_cbc();
    case 256: return EVP_aes_256_cbc();
    default: return 0;
    }
}

} // namespace

encrcdsa::encrcdsa()
    : m_chunk_size(0)
    , m_key_bits(0)
    , m_unlocked(false)
    , m_cipher_ctx(EVP_CIPHER_CTX_new())
{
    memset(m_aes_key, 0, sizeof(m_aes_key));
    memset(m_hmac_key, 0, sizeof(m_hmac_key));
}

encrcdsa::~encrcdsa()
{
    wipe_keys();
    EVP_CIPHER_CTX_free(static_cast<EVP_CIPHER_CTX *>(m_cipher_ctx));
}

void encrcdsa::wipe_keys()
{
    OPENSSL_cleanse(m_aes_key, sizeof(m_aes_key));
    OPENSSL_cleanse(m_hmac_key, sizeof(m_hmac_key));
    m_unlocked = false;
}

void encrcdsa::cleanse(void *data, size_t length)
{
    OPENSSL_cleanse(data, length);
}

bool encrcdsa::is_encrypted(const char *token_path)
{
    ifstream token(token_path, ios::binary);
    char signature[8];
    return token.read(signature, sizeof(signature)) && memcmp(signature, "encrcdsa", 8) == 0;
}

bool encrcdsa::load(const char *token_path, string &error)
{
    ifstream token(token_path, ios::binary);
    if (!token) {
        error = "cannot open token file";
        return false;
    }
    vector<unsigned char> data((istreambuf_iterator<char>(token)), istreambuf_iterator<char>());
    reader r(data);

    if (!r.has(0, HEADER_SIZE) || memcmp(&data[0], "encrcdsa", 8) != 0) {
        error = "token is not an encrcdsa header";
        return false;
    }
    if (r.u32(8) != 2) {
        error = "unsupported encrcdsa version " + to_string(r.u32(8));
        return false;
    }
    if (r.u32(20) != CSSM_ALGID_AES) {
        error = "unsupported data encryption algorithm " + to_string(r.u32(20));
        return false;
    }

    m_key_bits = r.u32(24);
    if (m_key_bits != 128 && m_key_bits != 256) {
        error = "unsupported AES key size " + to_string(m_key_bits);
        return false;
    }

    m_chunk_size = r.u32(52);
    if (m_chunk_size < 16 || m_chunk_size > (1 << 20) || (m_chunk_size & (m_chunk_size - 1))) {
        error = "invalid encryption block size " + to_string(m_chunk_size);
        return false;
    }

    uint32_t key_count = r.u32(72);
    if (key_count > 64 || !r.has(HEADER_SIZE, size_t(key_count) * KEY_POINTER_SIZE)) {
        error = "invalid key count " + to_string(key_count);
        return false;
    }

    m_slots.clear();
    for (uint32_t i = 0; i < key_count; ++i) {
        size_t pointer = HEADER_SIZE + i * KEY_POINTER_SIZE;
        if (r.u32(pointer) != KEY_TYPE_PASSWORD)
            continue; // e.g. certificate/public-key slots

        uint64_t offset = r.u64(pointer + 4);
        if (offset > data.size() || !r.has(size_t(offset), PASSWORD_SLOT_SIZE))
            continue;
        size_t o = size_t(offset);

        if (r.u32(o) != CSSM_ALGID_PKCS5_PBKDF2)
            continue;

        password_slot slot;
        slot.kdf_iterations = r.u32(o + 8);
        uint32_t salt_length = r.u32(o + 12);
        uint32_t iv_length = r.u32(o + 48);
        slot.wrap_key_bits = r.u32(o + 84);
        slot.wrap_algorithm = r.u32(o + 88);
        uint32_t blob_length = r.u32(o + 100);

        if (salt_length > 32 || iv_length > 32 || slot.kdf_iterations == 0
            || slot.wrap_key_bits == 0 || slot.wrap_key_bits > 256 || slot.wrap_key_bits % 64
            || blob_length == 0 || blob_length > 4096 || !r.has(o + PASSWORD_SLOT_SIZE, blob_length))
            continue;

        slot.salt = r.bytes(o + 16, salt_length);
        slot.wrap_iv = r.bytes(o + 52, iv_length);
        slot.wrapped_keys = r.bytes(o + PASSWORD_SLOT_SIZE, blob_length);
        m_slots.push_back(slot);
    }

    if (m_slots.empty()) {
        error = "no usable password key slot in token";
        return false;
    }

    return true;
}

bool encrcdsa::unwrap_slot(const password_slot &slot, const char *password,
    size_t password_length, string &error)
{
    const size_t kek_length = slot.wrap_key_bits / 8;
    unsigned char kek[32];
    unsigned char iv[16] = {};
    const EVP_CIPHER *cipher = 0;

    switch (slot.wrap_algorithm) {
    case CSSM_ALGID_3DES_3KEY_EDE:
        if (kek_length != 24 || slot.wrap_iv.size() < 8) {
            error = "malformed 3DES key slot";
            return false;
        }
        cipher = EVP_des_ede3_cbc();
        memcpy(iv, slot.wrap_iv.data(), 8);
        break;
    case CSSM_ALGID_AES:
        cipher = aes_cbc_for_bits(slot.wrap_key_bits);
        if (!cipher || slot.wrap_iv.size() > 16) {
            error = "malformed AES key slot";
            return false;
        }
        // The 8-byte IV in the header is zero-extended to the AES block size
        memcpy(iv, slot.wrap_iv.data(), slot.wrap_iv.size());
        break;
    default:
        error = "unsupported key wrapping algorithm " + to_string(slot.wrap_algorithm);
        return false;
    }

    if (!PKCS5_PBKDF2_HMAC_SHA1(password, int(password_length),
            slot.salt.data(), int(slot.salt.size()), int(slot.kdf_iterations),
            int(kek_length), kek)) {
        error = "key derivation failed";
        return false;
    }

    vector<unsigned char> plain(slot.wrapped_keys.size() + 32);
    int length = 0, final_length = 0;
    EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
    bool ok = ctx
        && EVP_DecryptInit_ex(ctx, cipher, 0, kek, iv)
        && EVP_DecryptUpdate(ctx, plain.data(), &length,
            slot.wrapped_keys.data(), int(slot.wrapped_keys.size()))
        && EVP_DecryptFinal_ex(ctx, plain.data() + length, &final_length); // checks padding
    EVP_CIPHER_CTX_free(ctx);
    OPENSSL_cleanse(kek, sizeof(kek));

    const size_t aes_key_length = m_key_bits / 8;
    const size_t needed = aes_key_length + HMAC_KEY_SIZE + sizeof(KEY_BLOB_MAGIC);
    size_t plain_length = size_t(length) + size_t(final_length);

    // A wrong password almost always fails the padding check; the magic
    // trailer catches the rest.
    ok = ok && plain_length >= needed
        && memcmp(&plain[aes_key_length + HMAC_KEY_SIZE], KEY_BLOB_MAGIC, sizeof(KEY_BLOB_MAGIC)) == 0;

    if (ok) {
        memcpy(m_aes_key, &plain[0], aes_key_length);
        memcpy(m_hmac_key, &plain[aes_key_length], HMAC_KEY_SIZE);
    } else {
        error = "incorrect password";
    }

    OPENSSL_cleanse(plain.data(), plain.size());
    return ok;
}

bool encrcdsa::unlock(const char *password, size_t password_length, string &error)
{
    wipe_keys();

    if (!m_cipher_ctx) {
        error = "failed to allocate cipher context";
        return false;
    }

    for (const password_slot &slot : m_slots) {
        if (!unwrap_slot(slot, password, password_length, error))
            continue;

        EVP_CIPHER_CTX *ctx = static_cast<EVP_CIPHER_CTX *>(m_cipher_ctx);
        if (!EVP_DecryptInit_ex(ctx, aes_cbc_for_bits(m_key_bits), 0, m_aes_key, 0)
            || !EVP_CIPHER_CTX_set_padding(ctx, 0)) {
            wipe_keys();
            error = "failed to initialize AES";
            return false;
        }

        m_unlocked = true;
        return true;
    }

    return false;
}

bool encrcdsa::decrypt_chunk(uint32_t chunk_index, const unsigned char *in, unsigned char *out)
{
    if (!m_unlocked)
        return false;

    unsigned char index[4] = {
        static_cast<unsigned char>(chunk_index >> 24), static_cast<unsigned char>(chunk_index >> 16),
        static_cast<unsigned char>(chunk_index >> 8), static_cast<unsigned char>(chunk_index)
    };
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int digest_length = 0;
    if (!HMAC(EVP_sha1(), m_hmac_key, HMAC_KEY_SIZE, index, sizeof(index), digest, &digest_length)
        || digest_length < 16)
        return false;

    // Re-initializing with only an IV keeps the expanded key schedule
    EVP_CIPHER_CTX *ctx = static_cast<EVP_CIPHER_CTX *>(m_cipher_ctx);
    int out_length = 0;
    return EVP_DecryptInit_ex(ctx, 0, 0, 0, digest)
        && EVP_DecryptUpdate(ctx, out, &out_length, in, int(m_chunk_size))
        && out_length == int(m_chunk_size);
}
