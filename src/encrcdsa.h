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

#ifndef SPARSEBUNDLEFS_ENCRCDSA_H
#define SPARSEBUNDLEFS_ENCRCDSA_H

#include <stddef.h>
#include <stdint.h>

#include <string>
#include <vector>

/*
    Support for encrypted sparse bundles ("encrcdsa" version 2).

    An encrypted sparse bundle keeps an encrcdsa v2 header in its `token`
    file. The header holds one or more key slots; each password slot wraps
    the volume's AES key and HMAC-SHA1 key with a key derived from the
    password (PBKDF2-HMAC-SHA1), using either 3DES-EDE3-CBC (older macOS)
    or AES-192-CBC (current macOS).

    The bands hold the image encrypted with AES-CBC in chunks of the
    header's block size (512 bytes). Each chunk's IV is the first 16
    bytes of HMAC-SHA1(hmac_key, chunk index), where the chunk index is
    a 32-bit big-endian number counted from the start of the chunk's
    *band*, not from the start of the image.
*/
class encrcdsa
{
public:
    encrcdsa();
    ~encrcdsa();

    encrcdsa(const encrcdsa &) = delete;
    encrcdsa &operator=(const encrcdsa &) = delete;

    // True if `token_path` exists and starts with the encrcdsa signature
    static bool is_encrypted(const char *token_path);

    // Parse the header in `token_path`. Returns false and sets `error` on failure.
    bool load(const char *token_path, std::string &error);

    // Try `password` against every password key slot. On success the
    // data keys are ready for decrypt_chunk(). Returns false and sets
    // `error` if no slot accepts the password.
    bool unlock(const char *password, size_t password_length, std::string &error);

    // Overwrite sensitive memory (e.g. a password) in a way the compiler won't elide
    static void cleanse(void *data, size_t length);

    // Size in bytes of each independently encrypted chunk
    uint32_t chunk_size() const { return m_chunk_size; }

    // Decrypt one chunk_size() block. `chunk_index` is the index of the
    // chunk within its band. Returns false on a crypto library error.
    bool decrypt_chunk(uint32_t chunk_index, const unsigned char *in, unsigned char *out);

private:
    struct password_slot {
        uint32_t kdf_iterations;
        std::vector<unsigned char> salt;
        std::vector<unsigned char> wrap_iv;
        uint32_t wrap_key_bits;
        uint32_t wrap_algorithm;
        std::vector<unsigned char> wrapped_keys;
    };

    bool unwrap_slot(const password_slot &slot, const char *password,
        size_t password_length, std::string &error);
    void wipe_keys();

    uint32_t m_chunk_size;
    uint32_t m_key_bits;
    std::vector<password_slot> m_slots;
    unsigned char m_aes_key[32];
    unsigned char m_hmac_key[20];
    bool m_unlocked;
    void *m_cipher_ctx; // EVP_CIPHER_CTX, kept opaque to avoid leaking OpenSSL headers
};

#endif
