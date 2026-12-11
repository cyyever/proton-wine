/*
 * Copyright (c) 2021 Santino Mazza
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#include <bcrypt.h>

#ifndef NCRYPT_MACHINE_KEY_FLAG
#define NCRYPT_MACHINE_KEY_FLAG 0x00000020
#endif

#ifndef NCRYPT_OVERWRITE_KEY_FLAG
#define NCRYPT_OVERWRITE_KEY_FLAG 0x00000080
#endif

#ifndef NCRYPT_DO_NOT_FINALIZE_FLAG
#define NCRYPT_DO_NOT_FINALIZE_FLAG 0x00000400
#endif

#ifndef NCRYPT_PERSIST_ONLY_FLAG
#define NCRYPT_PERSIST_ONLY_FLAG 0x40000000
#endif

#ifndef NCRYPT_PERSIST_FLAG
#define NCRYPT_PERSIST_FLAG 0x80000000
#endif

#ifndef NCRYPT_RSA_ALGORITHM_GROUP
#define NCRYPT_RSA_ALGORITHM_GROUP BCRYPT_RSA_ALGORITHM
#endif

#ifndef NCRYPT_DSA_ALGORITHM_GROUP
#define NCRYPT_DSA_ALGORITHM_GROUP BCRYPT_DSA_ALGORITHM
#endif

#ifndef NCRYPT_DH_ALGORITHM_GROUP
#define NCRYPT_DH_ALGORITHM_GROUP BCRYPT_DH_ALGORITHM
#endif

#ifndef NCRYPT_ECDSA_ALGORITHM_GROUP
#define NCRYPT_ECDSA_ALGORITHM_GROUP BCRYPT_ECDSA_ALGORITHM
#endif

#ifndef NCRYPT_ECDH_ALGORITHM_GROUP
#define NCRYPT_ECDH_ALGORITHM_GROUP BCRYPT_ECDH_ALGORITHM
#endif

#ifndef NCRYPT_ECC_CURVE_NAME_PROPERTY
#define NCRYPT_ECC_CURVE_NAME_PROPERTY BCRYPT_ECC_CURVE_NAME
#endif

#ifndef MS_KEY_STORAGE_PROVIDER
#define MS_KEY_STORAGE_PROVIDER L"Microsoft Software Key Storage Provider"
#endif

#define NCRYPT_OBJECT_MAGIC 0x52434e57 /* 'WNCR' */

enum algid
{
    /* symmetric */
    ALG_3DES,
    AES,
    ALG_RC4,
    /* asymmetric */
    RSA,
    RSA_SIGN,
    DSA,
    DH,
    ECDSA,
    ECDSA_P256,
    ECDSA_P384,
    ECDSA_P521,
    ECDH,
    ECDH_P256,
    ECDH_P384,
    ECDH_P521,
};

struct key
{
    enum algid algid;
    enum algid curve_algid;
    enum algid bcrypt_algid;
    BCRYPT_KEY_HANDLE bcrypt_key;
    WCHAR *name;
    DWORD keyspec;
    DWORD flags;
    BOOL finalized;
};

struct storage_provider
{
};

struct secret
{
    BCRYPT_SECRET_HANDLE bcrypt_secret;
};

enum object_type
{
    KEY,
    STORAGE_PROVIDER,
    SECRET,
};

struct object_property
{
    WCHAR *key;
    DWORD value_size;
    void *value;
};

struct object
{
    DWORD magic;
    enum object_type type;
    DWORD num_properties;
    struct object_property *properties;
    union
    {
        struct key key;
        struct storage_provider storage_provider;
        struct secret secret;
    };
};
