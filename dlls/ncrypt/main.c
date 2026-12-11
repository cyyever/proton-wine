/*
 * New cryptographic library (ncrypt.dll)
 *
 * Copyright 2016 Alex Henrie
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

#include <stdarg.h>
#include <stdlib.h>
#include <wctype.h>

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "windef.h"
#include "winbase.h"
#include "ncrypt.h"
#include "bcrypt.h"
#include "ncrypt_internal.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(ncrypt);

C_ASSERT(sizeof(NCryptBuffer) == sizeof(BCryptBuffer));
C_ASSERT(sizeof(NCryptBufferDesc) == sizeof(BCryptBufferDesc));

#define PERSISTED_KEY_MAGIC    0x594b434e /* 'NCKY' */
#define PERSISTED_KEY_VERSION  1
#define PERSISTED_KEY_MAX_PART (64 * 1024)

#define ALG_FLAG_KSP_SUPPORTED    0x0001
#define ALG_FLAG_CAN_CREATE_KEY   0x0002
#define ALG_FLAG_VARIABLE_KEY_LEN 0x0004
#define ALG_FLAG_ECC              0x0008
#define ALG_FLAG_GENERIC_ECC      0x0010

struct algorithm_info
{
    enum algid algid;
    const WCHAR *name;
    const WCHAR *group;
    DWORD alg_class;
    DWORD alg_ops;
    DWORD flags;
    BCRYPT_ALG_HANDLE bcrypt_alg;
    BCRYPT_ALG_HANDLE import_alg;
    enum algid default_curve;
    NCRYPT_SUPPORTED_LENGTHS lengths;
    DWORD block_len;
    DWORD sig_len;
    const WCHAR *public_blob_type;
    const WCHAR *private_blob_type;
};

static const struct algorithm_info algorithm_table[] =
{
    {
        RSA, BCRYPT_RSA_ALGORITHM, NCRYPT_RSA_ALGORITHM_GROUP,
        BCRYPT_ASYMMETRIC_ENCRYPTION_INTERFACE,
        BCRYPT_ASYMMETRIC_ENCRYPTION_OPERATION | BCRYPT_SIGNATURE_OPERATION,
        ALG_FLAG_KSP_SUPPORTED | ALG_FLAG_CAN_CREATE_KEY | ALG_FLAG_VARIABLE_KEY_LEN,
        BCRYPT_RSA_ALG_HANDLE, BCRYPT_RSA_ALG_HANDLE, RSA,
        {512, 16384, 8, 1024}, 128, 128,
        BCRYPT_RSAPUBLIC_BLOB, BCRYPT_RSAPRIVATE_BLOB,
    },
    {
        RSA_SIGN, BCRYPT_RSA_SIGN_ALGORITHM, NCRYPT_RSA_ALGORITHM_GROUP,
        BCRYPT_SIGNATURE_INTERFACE, BCRYPT_SIGNATURE_OPERATION,
        ALG_FLAG_CAN_CREATE_KEY | ALG_FLAG_VARIABLE_KEY_LEN,
        BCRYPT_RSA_SIGN_ALG_HANDLE, BCRYPT_RSA_ALG_HANDLE, RSA_SIGN,
        {512, 16384, 8, 1024}, 128, 128,
        BCRYPT_RSAPUBLIC_BLOB, BCRYPT_RSAPRIVATE_BLOB,
    },
    {
        DSA, BCRYPT_DSA_ALGORITHM, NCRYPT_DSA_ALGORITHM_GROUP,
        BCRYPT_SIGNATURE_INTERFACE, BCRYPT_SIGNATURE_OPERATION,
        ALG_FLAG_KSP_SUPPORTED | ALG_FLAG_CAN_CREATE_KEY | ALG_FLAG_VARIABLE_KEY_LEN,
        BCRYPT_DSA_ALG_HANDLE, BCRYPT_DSA_ALG_HANDLE, DSA,
        {512, 3072, 64, 1024}, 128, 40,
        BCRYPT_DSA_PUBLIC_BLOB, BCRYPT_DSA_PRIVATE_BLOB,
    },
    {
        DH, BCRYPT_DH_ALGORITHM, NCRYPT_DH_ALGORITHM_GROUP,
        BCRYPT_SECRET_AGREEMENT_INTERFACE, BCRYPT_SECRET_AGREEMENT_OPERATION,
        ALG_FLAG_KSP_SUPPORTED | ALG_FLAG_CAN_CREATE_KEY | ALG_FLAG_VARIABLE_KEY_LEN,
        BCRYPT_DH_ALG_HANDLE, BCRYPT_DH_ALG_HANDLE, DH,
        {512, 4096, 64, 1024}, 128, 0,
        BCRYPT_DH_PUBLIC_BLOB, BCRYPT_DH_PRIVATE_BLOB,
    },
    {
        ECDSA, BCRYPT_ECDSA_ALGORITHM, NCRYPT_ECDSA_ALGORITHM_GROUP,
        BCRYPT_SIGNATURE_INTERFACE, BCRYPT_SIGNATURE_OPERATION,
        ALG_FLAG_KSP_SUPPORTED | ALG_FLAG_CAN_CREATE_KEY | ALG_FLAG_ECC | ALG_FLAG_GENERIC_ECC,
        BCRYPT_ECDSA_P256_ALG_HANDLE, BCRYPT_ECDSA_P256_ALG_HANDLE, ECDSA_P256,
        {256, 521, 0, 256}, 32, 64,
        BCRYPT_ECCPUBLIC_BLOB, BCRYPT_ECCPRIVATE_BLOB,
    },
    {
        ECDSA_P256, BCRYPT_ECDSA_P256_ALGORITHM, NCRYPT_ECDSA_ALGORITHM_GROUP,
        BCRYPT_SIGNATURE_INTERFACE, BCRYPT_SIGNATURE_OPERATION,
        ALG_FLAG_KSP_SUPPORTED | ALG_FLAG_CAN_CREATE_KEY | ALG_FLAG_ECC,
        BCRYPT_ECDSA_P256_ALG_HANDLE, BCRYPT_ECDSA_P256_ALG_HANDLE, ECDSA_P256,
        {256, 256, 0, 256}, 32, 64,
        BCRYPT_ECCPUBLIC_BLOB, BCRYPT_ECCPRIVATE_BLOB,
    },
    {
        ECDSA_P384, BCRYPT_ECDSA_P384_ALGORITHM, NCRYPT_ECDSA_ALGORITHM_GROUP,
        BCRYPT_SIGNATURE_INTERFACE, BCRYPT_SIGNATURE_OPERATION,
        ALG_FLAG_KSP_SUPPORTED | ALG_FLAG_CAN_CREATE_KEY | ALG_FLAG_ECC,
        BCRYPT_ECDSA_P384_ALG_HANDLE, BCRYPT_ECDSA_P384_ALG_HANDLE, ECDSA_P384,
        {384, 384, 0, 384}, 48, 96,
        BCRYPT_ECCPUBLIC_BLOB, BCRYPT_ECCPRIVATE_BLOB,
    },
    {
        ECDSA_P521, BCRYPT_ECDSA_P521_ALGORITHM, NCRYPT_ECDSA_ALGORITHM_GROUP,
        BCRYPT_SIGNATURE_INTERFACE, BCRYPT_SIGNATURE_OPERATION,
        ALG_FLAG_KSP_SUPPORTED | ALG_FLAG_CAN_CREATE_KEY | ALG_FLAG_ECC,
        BCRYPT_ECDSA_P521_ALG_HANDLE, BCRYPT_ECDSA_P521_ALG_HANDLE, ECDSA_P521,
        {521, 521, 0, 521}, 66, 132,
        BCRYPT_ECCPUBLIC_BLOB, BCRYPT_ECCPRIVATE_BLOB,
    },
    {
        ECDH, BCRYPT_ECDH_ALGORITHM, NCRYPT_ECDH_ALGORITHM_GROUP,
        BCRYPT_SECRET_AGREEMENT_INTERFACE, BCRYPT_SECRET_AGREEMENT_OPERATION,
        ALG_FLAG_KSP_SUPPORTED | ALG_FLAG_CAN_CREATE_KEY | ALG_FLAG_ECC | ALG_FLAG_GENERIC_ECC,
        BCRYPT_ECDH_P256_ALG_HANDLE, BCRYPT_ECDH_P256_ALG_HANDLE, ECDH_P256,
        {256, 521, 0, 256}, 32, 0,
        BCRYPT_ECCPUBLIC_BLOB, BCRYPT_ECCPRIVATE_BLOB,
    },
    {
        ECDH_P256, BCRYPT_ECDH_P256_ALGORITHM, NCRYPT_ECDH_ALGORITHM_GROUP,
        BCRYPT_SECRET_AGREEMENT_INTERFACE, BCRYPT_SECRET_AGREEMENT_OPERATION,
        ALG_FLAG_KSP_SUPPORTED | ALG_FLAG_CAN_CREATE_KEY | ALG_FLAG_ECC,
        BCRYPT_ECDH_P256_ALG_HANDLE, BCRYPT_ECDH_P256_ALG_HANDLE, ECDH_P256,
        {256, 256, 0, 256}, 32, 0,
        BCRYPT_ECCPUBLIC_BLOB, BCRYPT_ECCPRIVATE_BLOB,
    },
    {
        ECDH_P384, BCRYPT_ECDH_P384_ALGORITHM, NCRYPT_ECDH_ALGORITHM_GROUP,
        BCRYPT_SECRET_AGREEMENT_INTERFACE, BCRYPT_SECRET_AGREEMENT_OPERATION,
        ALG_FLAG_KSP_SUPPORTED | ALG_FLAG_CAN_CREATE_KEY | ALG_FLAG_ECC,
        BCRYPT_ECDH_P384_ALG_HANDLE, BCRYPT_ECDH_P384_ALG_HANDLE, ECDH_P384,
        {384, 384, 0, 384}, 48, 0,
        BCRYPT_ECCPUBLIC_BLOB, BCRYPT_ECCPRIVATE_BLOB,
    },
    {
        ECDH_P521, BCRYPT_ECDH_P521_ALGORITHM, NCRYPT_ECDH_ALGORITHM_GROUP,
        BCRYPT_SECRET_AGREEMENT_INTERFACE, BCRYPT_SECRET_AGREEMENT_OPERATION,
        ALG_FLAG_KSP_SUPPORTED | ALG_FLAG_CAN_CREATE_KEY | ALG_FLAG_ECC,
        BCRYPT_ECDH_P521_ALG_HANDLE, BCRYPT_ECDH_P521_ALG_HANDLE, ECDH_P521,
        {521, 521, 0, 521}, 66, 0,
        BCRYPT_ECCPUBLIC_BLOB, BCRYPT_ECCPRIVATE_BLOB,
    },
    {
        ALG_3DES, BCRYPT_3DES_ALGORITHM, BCRYPT_3DES_ALGORITHM,
        BCRYPT_CIPHER_INTERFACE, BCRYPT_CIPHER_OPERATION,
        ALG_FLAG_KSP_SUPPORTED,
        NULL, NULL, ALG_3DES,
        {192, 192, 0, 192}, 8, 0,
        NULL, NULL,
    },
    {
        AES, BCRYPT_AES_ALGORITHM, BCRYPT_AES_ALGORITHM,
        BCRYPT_CIPHER_INTERFACE, BCRYPT_CIPHER_OPERATION,
        ALG_FLAG_KSP_SUPPORTED,
        NULL, NULL, AES,
        {128, 256, 64, 128}, 16, 0,
        NULL, NULL,
    },
    {
        ALG_RC4, BCRYPT_RC4_ALGORITHM, BCRYPT_RC4_ALGORITHM,
        BCRYPT_CIPHER_INTERFACE, BCRYPT_CIPHER_OPERATION,
        ALG_FLAG_KSP_SUPPORTED,
        NULL, NULL, ALG_RC4,
        {8, 512, 8, 128}, 1, 0,
        NULL, NULL,
    },
};

struct blob_magic_info
{
    ULONG magic;
    enum algid algid;
    DWORD min_size;
    const WCHAR *default_blob_type;
    BOOL is_private;
};

static const struct blob_magic_info blob_magic_table[] =
{
    { BCRYPT_RSAPUBLIC_MAGIC,          RSA,        sizeof(BCRYPT_RSAKEY_BLOB),  BCRYPT_RSAPUBLIC_BLOB,      FALSE },
    { BCRYPT_RSAPRIVATE_MAGIC,         RSA,        sizeof(BCRYPT_RSAKEY_BLOB),  BCRYPT_RSAPRIVATE_BLOB,     TRUE  },
    { BCRYPT_RSAFULLPRIVATE_MAGIC,     RSA,        sizeof(BCRYPT_RSAKEY_BLOB),  BCRYPT_RSAFULLPRIVATE_BLOB, TRUE  },
    { BCRYPT_DSA_PUBLIC_MAGIC,         DSA,        sizeof(BCRYPT_DSA_KEY_BLOB), BCRYPT_DSA_PUBLIC_BLOB,     FALSE },
    { BCRYPT_DSA_PRIVATE_MAGIC,        DSA,        sizeof(BCRYPT_DSA_KEY_BLOB), BCRYPT_DSA_PRIVATE_BLOB,    TRUE  },
    { BCRYPT_DH_PUBLIC_MAGIC,          DH,         sizeof(BCRYPT_DH_KEY_BLOB),  BCRYPT_DH_PUBLIC_BLOB,      FALSE },
    { BCRYPT_DH_PRIVATE_MAGIC,         DH,         sizeof(BCRYPT_DH_KEY_BLOB),  BCRYPT_DH_PRIVATE_BLOB,     TRUE  },
    { BCRYPT_ECDSA_PUBLIC_P256_MAGIC,  ECDSA_P256, sizeof(BCRYPT_ECCKEY_BLOB),  BCRYPT_ECCPUBLIC_BLOB,      FALSE },
    { BCRYPT_ECDSA_PRIVATE_P256_MAGIC, ECDSA_P256, sizeof(BCRYPT_ECCKEY_BLOB),  BCRYPT_ECCPRIVATE_BLOB,     TRUE  },
    { BCRYPT_ECDSA_PUBLIC_P384_MAGIC,  ECDSA_P384, sizeof(BCRYPT_ECCKEY_BLOB),  BCRYPT_ECCPUBLIC_BLOB,      FALSE },
    { BCRYPT_ECDSA_PRIVATE_P384_MAGIC, ECDSA_P384, sizeof(BCRYPT_ECCKEY_BLOB),  BCRYPT_ECCPRIVATE_BLOB,     TRUE  },
    { BCRYPT_ECDSA_PUBLIC_P521_MAGIC,  ECDSA_P521, sizeof(BCRYPT_ECCKEY_BLOB),  BCRYPT_ECCPUBLIC_BLOB,      FALSE },
    { BCRYPT_ECDSA_PRIVATE_P521_MAGIC, ECDSA_P521, sizeof(BCRYPT_ECCKEY_BLOB),  BCRYPT_ECCPRIVATE_BLOB,     TRUE  },
    { BCRYPT_ECDH_PUBLIC_P256_MAGIC,   ECDH_P256,  sizeof(BCRYPT_ECCKEY_BLOB),  BCRYPT_ECCPUBLIC_BLOB,      FALSE },
    { BCRYPT_ECDH_PRIVATE_P256_MAGIC,  ECDH_P256,  sizeof(BCRYPT_ECCKEY_BLOB),  BCRYPT_ECCPRIVATE_BLOB,     TRUE  },
    { BCRYPT_ECDH_PUBLIC_P384_MAGIC,   ECDH_P384,  sizeof(BCRYPT_ECCKEY_BLOB),  BCRYPT_ECCPUBLIC_BLOB,      FALSE },
    { BCRYPT_ECDH_PRIVATE_P384_MAGIC,  ECDH_P384,  sizeof(BCRYPT_ECCKEY_BLOB),  BCRYPT_ECCPRIVATE_BLOB,     TRUE  },
    { BCRYPT_ECDH_PUBLIC_P521_MAGIC,   ECDH_P521,  sizeof(BCRYPT_ECCKEY_BLOB),  BCRYPT_ECCPUBLIC_BLOB,      FALSE },
    { BCRYPT_ECDH_PRIVATE_P521_MAGIC,  ECDH_P521,  sizeof(BCRYPT_ECCKEY_BLOB),  BCRYPT_ECCPRIVATE_BLOB,     TRUE  },
};

struct persisted_key_header
{
    DWORD magic;
    DWORD version;
    DWORD algid;
    DWORD curve_algid;
    DWORD bitlen;
    DWORD keyspec;
    DWORD key_flags;
    DWORD export_policy;
    DWORD key_usage;
    DWORD blob_type_len;
    DWORD blob_len;
    DWORD name_len;
};

static const struct algorithm_info *find_alg_by_id(enum algid algid)
{
    unsigned int i;
    for (i = 0; i < ARRAY_SIZE(algorithm_table); i++)
    {
        if (algorithm_table[i].algid == algid)
            return &algorithm_table[i];
    }
    return NULL;
}

static const struct algorithm_info *find_alg_by_name(const WCHAR *name)
{
    unsigned int i;
    if (!name) return NULL;
    for (i = 0; i < ARRAY_SIZE(algorithm_table); i++)
    {
        if (!lstrcmpiW(algorithm_table[i].name, name))
            return &algorithm_table[i];
    }
    return NULL;
}

static const struct blob_magic_info *find_blob_magic(ULONG magic)
{
    unsigned int i;
    for (i = 0; i < ARRAY_SIZE(blob_magic_table); i++)
    {
        if (blob_magic_table[i].magic == magic)
            return &blob_magic_table[i];
    }
    return NULL;
}

static SECURITY_STATUS map_ntstatus(NTSTATUS status)
{
    switch (status)
    {
    case STATUS_INVALID_HANDLE:      return NTE_INVALID_HANDLE;
    case STATUS_INVALID_SIGNATURE:   return NTE_BAD_SIGNATURE;
    case STATUS_SUCCESS:             return ERROR_SUCCESS;
    case STATUS_INVALID_PARAMETER:   return NTE_INVALID_PARAMETER;
    case STATUS_INVALID_BUFFER_SIZE: return NTE_INVALID_PARAMETER;
    case STATUS_NO_MEMORY:           return NTE_NO_MEMORY;
    case STATUS_NOT_SUPPORTED:       return NTE_NOT_SUPPORTED;
    case STATUS_NOT_IMPLEMENTED:     return NTE_NOT_SUPPORTED;
    case NTE_BAD_DATA:               return NTE_BAD_DATA;
    case STATUS_BUFFER_TOO_SMALL:    return NTE_BUFFER_TOO_SMALL;
    default:
        FIXME("unhandled status %#lx\n", status);
        return NTE_INTERNAL_ERROR;
    }
}

static struct object *allocate_object(enum object_type type)
{
    struct object *ret;
    if (!(ret = calloc(1, sizeof(*ret)))) return NULL;
    ret->magic = NCRYPT_OBJECT_MAGIC;
    ret->type = type;
    return ret;
}

static struct object *get_object(NCRYPT_HANDLE handle)
{
    struct object *object = (struct object *)handle;
    if (!object || object->magic != NCRYPT_OBJECT_MAGIC) return NULL;
    return object;
}

static struct object *get_key_object(NCRYPT_KEY_HANDLE handle)
{
    struct object *object = get_object(handle);
    if (!object || object->type != KEY) return NULL;
    return object;
}

static struct object *get_provider_object(NCRYPT_PROV_HANDLE handle)
{
    struct object *object = get_object(handle);
    if (!object || object->type != STORAGE_PROVIDER) return NULL;
    return object;
}

static struct object *get_secret_object(NCRYPT_SECRET_HANDLE handle)
{
    struct object *object = get_object(handle);
    if (!object || object->type != SECRET) return NULL;
    return object;
}

static void free_object_memory(struct object *object)
{
    unsigned int i;

    if (!object) return;
    if (object->type == KEY)
    {
        free(object->key.name);
        object->key.name = NULL;
    }
    for (i = 0; i < object->num_properties; i++)
    {
        free(object->properties[i].key);
        free(object->properties[i].value);
    }
    free(object->properties);
    object->magic = 0;
    free(object);
}

static BOOL resolve_ecc_curve_by_bitlen(enum algid base_algid, DWORD bitlen, enum algid *curve_algid)
{
    if (base_algid == ECDSA)
    {
        switch (bitlen)
        {
        case 256: *curve_algid = ECDSA_P256; return TRUE;
        case 384: *curve_algid = ECDSA_P384; return TRUE;
        case 521: *curve_algid = ECDSA_P521; return TRUE;
        default: return FALSE;
        }
    }
    if (base_algid == ECDH)
    {
        switch (bitlen)
        {
        case 256: *curve_algid = ECDH_P256; return TRUE;
        case 384: *curve_algid = ECDH_P384; return TRUE;
        case 521: *curve_algid = ECDH_P521; return TRUE;
        default: return FALSE;
        }
    }
    return FALSE;
}

static BOOL resolve_ecc_curve_by_name(enum algid base_algid, const WCHAR *name, enum algid *curve_algid)
{
    DWORD bitlen;

    if (!name) return FALSE;
    if (!lstrcmpiW(name, L"nistP256") || !lstrcmpiW(name, BCRYPT_ECC_CURVE_SECP256R1)
        || !lstrcmpiW(name, L"P-256") || !lstrcmpiW(name, L"P256"))
        bitlen = 256;
    else if (!lstrcmpiW(name, L"nistP384") || !lstrcmpiW(name, BCRYPT_ECC_CURVE_SECP384R1)
             || !lstrcmpiW(name, L"P-384") || !lstrcmpiW(name, L"P384"))
        bitlen = 384;
    else if (!lstrcmpiW(name, L"nistP521") || !lstrcmpiW(name, BCRYPT_ECC_CURVE_SECP521R1)
             || !lstrcmpiW(name, L"P-521") || !lstrcmpiW(name, L"P521"))
        bitlen = 521;
    else
        return FALSE;

    return resolve_ecc_curve_by_bitlen(base_algid, bitlen, curve_algid);
}

static struct object_property *get_object_property(struct object *object, const WCHAR *name)
{
    unsigned int i;
    for (i = 0; i < object->num_properties; i++)
    {
        struct object_property *property = &object->properties[i];
        if (!lstrcmpW(property->key, name)) return property;
    }
    return NULL;
}

struct object_property *add_object_property(struct object *object, const WCHAR *name)
{
    struct object_property *property;
    WCHAR *key_copy;

    if (!(key_copy = wcsdup(name)))
    {
        ERR("Error allocating memory.\n");
        return NULL;
    }

    if (!object->num_properties)
    {
        if (!(object->properties = malloc(sizeof(*property))))
        {
            ERR("Error allocating memory.\n");
            free(key_copy);
            return NULL;
        }
        property = &object->properties[object->num_properties++];
    }
    else
    {
        struct object_property *tmp;
        if (!(tmp = realloc(object->properties, sizeof(*property) * (object->num_properties + 1))))
        {
            ERR("Error allocating memory.\n");
            free(key_copy);
            return NULL;
        }
        object->properties = tmp;
        property = &object->properties[object->num_properties++];
    }

    memset(property, 0, sizeof(*property));
    property->key = key_copy;
    return property;
}

static SECURITY_STATUS set_object_property(struct object *object, const WCHAR *name, const BYTE *value, DWORD value_size)
{
    struct object_property *property;
    void *tmp;

    if (value_size && !value) return NTE_INVALID_PARAMETER;

    property = get_object_property(object, name);
    if (!property && !(property = add_object_property(object, name))) return NTE_NO_MEMORY;

    if (!value_size)
    {
        free(property->value);
        property->value = NULL;
        property->value_size = 0;
        return ERROR_SUCCESS;
    }

    if (!(tmp = realloc(property->value, value_size)))
    {
        ERR("Error allocating memory.\n");
        return NTE_NO_MEMORY;
    }

    property->value = tmp;
    property->value_size = value_size;
    memcpy(property->value, value, value_size);
    return ERROR_SUCCESS;
}

static void update_ecc_curve_properties(struct object *object, enum algid curve_algid)
{
    const struct algorithm_info *curve_info = find_alg_by_id(curve_algid);
    DWORD bitlen, block_len, sig_len;

    if (!curve_info) return;
    bitlen = curve_info->lengths.dwDefaultLength;
    block_len = curve_info->block_len;
    sig_len = curve_info->sig_len;

    object->key.curve_algid = curve_algid;
    set_object_property(object, NCRYPT_LENGTH_PROPERTY, (const BYTE *)&bitlen, sizeof(bitlen));
    set_object_property(object, BCRYPT_PUBLIC_KEY_LENGTH, (const BYTE *)&bitlen, sizeof(bitlen));
    set_object_property(object, NCRYPT_BLOCK_LENGTH_PROPERTY, (const BYTE *)&block_len, sizeof(block_len));
    if (sig_len)
        set_object_property(object, BCRYPT_SIGNATURE_LENGTH, (const BYTE *)&sig_len, sizeof(sig_len));
}

static void update_variable_length_properties(struct object *object, enum algid algid, DWORD bitlen)
{
    DWORD block_len = (bitlen + 7) / 8;
    DWORD sig_len = 0;

    set_object_property(object, NCRYPT_LENGTH_PROPERTY, (const BYTE *)&bitlen, sizeof(bitlen));
    set_object_property(object, BCRYPT_PUBLIC_KEY_LENGTH, (const BYTE *)&bitlen, sizeof(bitlen));
    set_object_property(object, NCRYPT_BLOCK_LENGTH_PROPERTY, (const BYTE *)&block_len, sizeof(block_len));

    if (algid == RSA || algid == RSA_SIGN)
        sig_len = block_len;
    else if (algid == DSA)
        sig_len = 40;

    if (sig_len)
        set_object_property(object, BCRYPT_SIGNATURE_LENGTH, (const BYTE *)&sig_len, sizeof(sig_len));
}

static struct object *create_key_object(enum algid algid, NCRYPT_PROV_HANDLE provider)
{
    const struct algorithm_info *info = find_alg_by_id(algid);
    struct object *object;
    DWORD dw_value;

    if (!info || !(info->flags & ALG_FLAG_CAN_CREATE_KEY))
    {
        ERR("Invalid algid %#x\n", algid);
        return NULL;
    }

    if (!(object = allocate_object(KEY))) return NULL;

    object->key.algid = info->algid;
    object->key.curve_algid = info->default_curve;
    object->key.bcrypt_algid = info->default_curve;

    set_object_property(object, NCRYPT_ALGORITHM_PROPERTY, (const BYTE *)info->name,
                        (wcslen(info->name) + 1) * sizeof(WCHAR));
    set_object_property(object, NCRYPT_ALGORITHM_GROUP_PROPERTY, (const BYTE *)info->group,
                        (wcslen(info->group) + 1) * sizeof(WCHAR));
    set_object_property(object, NCRYPT_LENGTHS_PROPERTY, (const BYTE *)&info->lengths,
                        sizeof(info->lengths));

    if (info->flags & ALG_FLAG_ECC)
    {
        update_ecc_curve_properties(object, info->default_curve);
    }
    else
    {
        set_object_property(object, NCRYPT_BLOCK_LENGTH_PROPERTY, (const BYTE *)&info->block_len,
                            sizeof(info->block_len));
        if (info->sig_len)
            set_object_property(object, BCRYPT_SIGNATURE_LENGTH, (const BYTE *)&info->sig_len,
                                sizeof(info->sig_len));
    }

    dw_value = 0;
    set_object_property(object, NCRYPT_EXPORT_POLICY_PROPERTY, (const BYTE *)&dw_value, sizeof(dw_value));
    dw_value = NCRYPT_ALLOW_ALL_USAGES;
    set_object_property(object, NCRYPT_KEY_USAGE_PROPERTY, (const BYTE *)&dw_value, sizeof(dw_value));
    dw_value = 0;
    set_object_property(object, NCRYPT_KEY_TYPE_PROPERTY, (const BYTE *)&dw_value, sizeof(dw_value));
    set_object_property(object, NCRYPT_PROVIDER_HANDLE_PROPERTY, (const BYTE *)&provider, sizeof(provider));
    return object;
}

static BOOL ensure_directory_exists(const WCHAR *path)
{
    WCHAR buf[MAX_PATH];
    WCHAR *p;
    DWORD len = wcslen(path);

    if (!len || len >= ARRAY_SIZE(buf)) return FALSE;
    memcpy(buf, path, (len + 1) * sizeof(WCHAR));

    for (p = buf; *p; p++)
    {
        if ((*p == '\\' || *p == '/') && p > buf && p[-1] != ':')
        {
            WCHAR saved = *p;
            *p = 0;
            CreateDirectoryW(buf, NULL);
            *p = saved;
        }
    }
    if (!CreateDirectoryW(buf, NULL) && GetLastError() != ERROR_ALREADY_EXISTS) return FALSE;
    return TRUE;
}

static BOOL get_keys_directory(WCHAR *dir, DWORD dir_cap, BOOL create)
{
    static const WCHAR sub_keys[] = L"\\Microsoft\\Crypto\\Keys";
    static const WCHAR sub_appdata_keys[] = L"\\AppData\\Local\\Microsoft\\Crypto\\Keys";
    WCHAR base[MAX_PATH];
    const WCHAR *suffix = sub_keys;
    DWORD len;

    len = GetEnvironmentVariableW(L"LOCALAPPDATA", base, ARRAY_SIZE(base));
    if (!len || len >= ARRAY_SIZE(base))
    {
        len = GetEnvironmentVariableW(L"USERPROFILE", base, ARRAY_SIZE(base));
        if (len && len < ARRAY_SIZE(base))
        {
            suffix = sub_appdata_keys;
        }
        else
        {
            len = GetTempPathW(ARRAY_SIZE(base), base);
            if (!len || len >= ARRAY_SIZE(base)) return FALSE;
            suffix = sub_keys;
        }
    }

    while (len > 0 && (base[len - 1] == '\\' || base[len - 1] == '/'))
        base[--len] = 0;

    if (len + wcslen(suffix) + 1 > dir_cap) return FALSE;
    memcpy(dir, base, len * sizeof(WCHAR));
    wcscpy(dir + len, suffix);

    if (create && !ensure_directory_exists(dir)) return FALSE;
    return TRUE;
}

static BOOL build_key_file_path(const WCHAR *name, DWORD keyspec, DWORD flags, WCHAR *path, DWORD path_cap,
                                WCHAR *dir_out, DWORD dir_cap, BOOL create_dir)
{
    static const WCHAR hex_digits[] = L"0123456789abcdef";
    BCRYPT_HASH_HANDLE hash_handle = NULL;
    DWORD machine_flag = (flags & NCRYPT_MACHINE_KEY_FLAG) ? 1 : 0;
    WCHAR dir[MAX_PATH];
    WCHAR lower_chunk[64];
    UCHAR digest[32];
    WCHAR filename[69]; /* 64 hex chars + ".key" + NUL */
    NTSTATUS status;
    DWORD dir_len, i, pos;
    size_t name_len, idx;

    if (!name || !name[0]) return FALSE;
    if (!get_keys_directory(dir, ARRAY_SIZE(dir), create_dir)) return FALSE;

    status = BCryptCreateHash(BCRYPT_SHA256_ALG_HANDLE, &hash_handle, NULL, 0, NULL, 0, 0);
    if (status != STATUS_SUCCESS) return FALSE;

    status = BCryptHashData(hash_handle, (UCHAR *)&machine_flag, sizeof(machine_flag), 0);
    if (status == STATUS_SUCCESS)
        status = BCryptHashData(hash_handle, (UCHAR *)&keyspec, sizeof(keyspec), 0);

    name_len = wcslen(name);
    for (idx = 0; status == STATUS_SUCCESS && idx < name_len; )
    {
        DWORD chunk_len = 0;
        while (idx < name_len && chunk_len < ARRAY_SIZE(lower_chunk))
            lower_chunk[chunk_len++] = (WCHAR)towlower(name[idx++]);
        status = BCryptHashData(hash_handle, (UCHAR *)lower_chunk, chunk_len * sizeof(WCHAR), 0);
    }

    if (status == STATUS_SUCCESS)
        status = BCryptFinishHash(hash_handle, digest, sizeof(digest), 0);
    BCryptDestroyHash(hash_handle);
    if (status != STATUS_SUCCESS) return FALSE;

    pos = 0;
    for (i = 0; i < sizeof(digest); i++)
    {
        filename[pos++] = hex_digits[(digest[i] >> 4) & 0xf];
        filename[pos++] = hex_digits[digest[i] & 0xf];
    }
    filename[pos++] = '.';
    filename[pos++] = 'k';
    filename[pos++] = 'e';
    filename[pos++] = 'y';
    filename[pos] = 0;

    dir_len = wcslen(dir);
    if (dir_len + 1 + pos + 1 > path_cap) return FALSE;
    memcpy(path, dir, dir_len * sizeof(WCHAR));
    path[dir_len] = '\\';
    memcpy(path + dir_len + 1, filename, (pos + 1) * sizeof(WCHAR));

    if (dir_out)
    {
        if (dir_len + 1 > dir_cap) return FALSE;
        memcpy(dir_out, dir, (dir_len + 1) * sizeof(WCHAR));
    }
    return TRUE;
}

static BOOL persisted_key_exists(const WCHAR *name, DWORD keyspec, DWORD flags)
{
    WCHAR path[MAX_PATH];
    if (!build_key_file_path(name, keyspec, flags, path, ARRAY_SIZE(path), NULL, 0, FALSE))
        return FALSE;
    return GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES;
}

static BOOL write_all(HANDLE file, const void *buf, DWORD len)
{
    const BYTE *p = buf;
    while (len > 0)
    {
        DWORD written = 0;
        if (!WriteFile(file, p, len, &written, NULL) || !written) return FALSE;
        p += written;
        len -= written;
    }
    return TRUE;
}

static BOOL read_all(HANDLE file, void *buf, DWORD len)
{
    BYTE *p = buf;
    while (len > 0)
    {
        DWORD got = 0;
        if (!ReadFile(file, p, len, &got, NULL) || !got) return FALSE;
        p += got;
        len -= got;
    }
    return TRUE;
}

static DWORD get_dword_property(struct object *object, const WCHAR *name, DWORD fallback)
{
    struct object_property *prop = get_object_property(object, name);
    if (!prop || prop->value_size != sizeof(DWORD)) return fallback;
    return *(DWORD *)prop->value;
}

static SECURITY_STATUS persist_key_to_disk(struct object *object)
{
    const struct algorithm_info *info = find_alg_by_id(object->key.algid);
    struct persisted_key_header hdr;
    const WCHAR *blob_type;
    WCHAR key_path[MAX_PATH], dir[MAX_PATH], tmp_path[MAX_PATH];
    BYTE *blob = NULL;
    DWORD blob_len = 0, move_flags;
    HANDLE file = INVALID_HANDLE_VALUE;
    NTSTATUS status;
    SECURITY_STATUS ret = ERROR_SUCCESS;

    if (!object->key.name) return ERROR_SUCCESS;
    if (!info || !info->private_blob_type) return NTE_NOT_SUPPORTED;

    blob_type = info->private_blob_type;
    status = BCryptExportKey(object->key.bcrypt_key, NULL, blob_type, NULL, 0, &blob_len, 0);
    if (status != STATUS_SUCCESS || !blob_len)
    {
        ERR("Failed to query private key blob size: %#lx\n", status);
        return map_ntstatus(status);
    }

    if (!(blob = malloc(blob_len))) return NTE_NO_MEMORY;

    status = BCryptExportKey(object->key.bcrypt_key, NULL, blob_type, blob, blob_len, &blob_len, 0);
    if (status != STATUS_SUCCESS)
    {
        ERR("Failed to export private key blob: %#lx\n", status);
        ret = map_ntstatus(status);
        goto done;
    }

    if (!build_key_file_path(object->key.name, object->key.keyspec, object->key.flags,
                             key_path, ARRAY_SIZE(key_path), dir, ARRAY_SIZE(dir), TRUE))
    {
        ERR("Failed to build persisted key path\n");
        ret = NTE_FAIL;
        goto done;
    }

    if (!GetTempFileNameW(dir, L"nck", 0, tmp_path))
    {
        ERR("GetTempFileNameW failed: %lu\n", GetLastError());
        ret = NTE_FAIL;
        goto done;
    }

    file = CreateFileW(tmp_path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE)
    {
        ERR("CreateFileW(%s) failed: %lu\n", wine_dbgstr_w(tmp_path), GetLastError());
        DeleteFileW(tmp_path);
        ret = NTE_FAIL;
        goto done;
    }

    memset(&hdr, 0, sizeof(hdr));
    hdr.magic = PERSISTED_KEY_MAGIC;
    hdr.version = PERSISTED_KEY_VERSION;
    hdr.algid = (DWORD)object->key.algid;
    hdr.curve_algid = (DWORD)object->key.curve_algid;
    hdr.bitlen = get_dword_property(object, NCRYPT_LENGTH_PROPERTY, 0);
    hdr.keyspec = object->key.keyspec;
    hdr.key_flags = object->key.flags & NCRYPT_MACHINE_KEY_FLAG;
    hdr.export_policy = get_dword_property(object, NCRYPT_EXPORT_POLICY_PROPERTY, 0);
    hdr.key_usage = get_dword_property(object, NCRYPT_KEY_USAGE_PROPERTY, NCRYPT_ALLOW_ALL_USAGES);
    hdr.blob_type_len = (DWORD)wcslen(blob_type) * (DWORD)sizeof(WCHAR);
    hdr.blob_len = blob_len;
    hdr.name_len = (DWORD)wcslen(object->key.name) * (DWORD)sizeof(WCHAR);

    if (!write_all(file, &hdr, sizeof(hdr))
        || !write_all(file, blob_type, hdr.blob_type_len)
        || !write_all(file, blob, hdr.blob_len)
        || !write_all(file, object->key.name, hdr.name_len))
    {
        ERR("Failed to write persisted key file: %lu\n", GetLastError());
        CloseHandle(file);
        DeleteFileW(tmp_path);
        ret = NTE_FAIL;
        goto done;
    }

    FlushFileBuffers(file);
    CloseHandle(file);
    file = INVALID_HANDLE_VALUE;

    move_flags = MOVEFILE_WRITE_THROUGH;
    if (object->key.flags & NCRYPT_OVERWRITE_KEY_FLAG)
        move_flags |= MOVEFILE_REPLACE_EXISTING;

    if (!MoveFileExW(tmp_path, key_path, move_flags))
    {
        DWORD err = GetLastError();
        DeleteFileW(tmp_path);
        if (err == ERROR_ALREADY_EXISTS || err == ERROR_FILE_EXISTS)
            ret = NTE_EXISTS;
        else
        {
            ERR("MoveFileExW(%s -> %s) failed: %lu\n", wine_dbgstr_w(tmp_path), wine_dbgstr_w(key_path), err);
            ret = NTE_FAIL;
        }
    }

done:
    if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
    if (blob)
    {
        SecureZeroMemory(blob, blob_len);
        free(blob);
    }
    return ret;
}

static SECURITY_STATUS load_persisted_key(NCRYPT_PROV_HANDLE provider, const WCHAR *name, DWORD keyspec, DWORD flags,
                                          struct object **out_object)
{
    struct persisted_key_header hdr;
    const struct algorithm_info *info, *curve_info;
    WCHAR key_path[MAX_PATH];
    LARGE_INTEGER file_size;
    HANDLE file = INVALID_HANDLE_VALUE;
    WCHAR *blob_type = NULL;
    WCHAR *stored_name = NULL;
    BYTE *blob = NULL;
    BCRYPT_ALG_HANDLE alg_handle;
    struct object *object = NULL;
    enum algid algid, curve_algid;
    NTSTATUS status;
    SECURITY_STATUS ret = NTE_BAD_KEYSET;
    DWORD dw_value;

    if (!build_key_file_path(name, keyspec, flags, key_path, ARRAY_SIZE(key_path), NULL, 0, FALSE))
        return NTE_BAD_KEYSET;

    file = CreateFileW(key_path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE)
        return NTE_BAD_KEYSET;

    if (!GetFileSizeEx(file, &file_size) || file_size.QuadPart < (LONGLONG)sizeof(hdr))
        goto done;

    if (!read_all(file, &hdr, sizeof(hdr)))
        goto done;

    if (hdr.magic != PERSISTED_KEY_MAGIC || hdr.version != PERSISTED_KEY_VERSION)
        goto done;

    if (!hdr.blob_type_len || !hdr.blob_len || hdr.blob_type_len > PERSISTED_KEY_MAX_PART
        || hdr.blob_len > PERSISTED_KEY_MAX_PART || hdr.name_len > PERSISTED_KEY_MAX_PART
        || (hdr.blob_type_len % sizeof(WCHAR)) || (hdr.name_len % sizeof(WCHAR)))
        goto done;

    if ((LONGLONG)sizeof(hdr) + (LONGLONG)hdr.blob_type_len + (LONGLONG)hdr.blob_len + (LONGLONG)hdr.name_len
        != file_size.QuadPart)
        goto done;

    if (!(blob_type = malloc(hdr.blob_type_len + sizeof(WCHAR)))
        || !(blob = malloc(hdr.blob_len))
        || !(stored_name = malloc(hdr.name_len + sizeof(WCHAR))))
    {
        ret = NTE_NO_MEMORY;
        goto done;
    }

    if (!read_all(file, blob_type, hdr.blob_type_len)
        || !read_all(file, blob, hdr.blob_len)
        || (hdr.name_len && !read_all(file, stored_name, hdr.name_len)))
        goto done;

    blob_type[hdr.blob_type_len / sizeof(WCHAR)] = 0;
    stored_name[hdr.name_len / sizeof(WCHAR)] = 0;

    algid = (enum algid)hdr.algid;
    curve_algid = (enum algid)hdr.curve_algid;

    info = find_alg_by_id(algid);
    if (!info || !(info->flags & ALG_FLAG_CAN_CREATE_KEY))
    {
        ret = NTE_NOT_SUPPORTED;
        goto done;
    }

    if (info->flags & ALG_FLAG_GENERIC_ECC)
    {
        curve_info = find_alg_by_id(curve_algid);
        if (!curve_info || !(curve_info->flags & ALG_FLAG_ECC) || (curve_info->flags & ALG_FLAG_GENERIC_ECC))
            goto done;
    }
    else
    {
        curve_algid = info->default_curve;
        curve_info = info;
    }

    alg_handle = curve_info->import_alg;
    if (!alg_handle)
    {
        ret = NTE_NOT_SUPPORTED;
        goto done;
    }

    if (!(object = create_key_object(algid, provider)))
    {
        ret = NTE_NO_MEMORY;
        goto done;
    }

    if (info->flags & ALG_FLAG_ECC)
    {
        update_ecc_curve_properties(object, curve_algid);
        object->key.bcrypt_algid = curve_algid;
    }

    status = BCryptImportKeyPair(alg_handle, NULL, blob_type, &object->key.bcrypt_key, blob, hdr.blob_len, 0);
    if (status != STATUS_SUCCESS)
    {
        ERR("Failed to import persisted key pair: %#lx\n", status);
        ret = map_ntstatus(status);
        goto done;
    }

    if ((info->flags & ALG_FLAG_VARIABLE_KEY_LEN) && hdr.bitlen)
        update_variable_length_properties(object, algid, hdr.bitlen);

    if (!(object->key.name = wcsdup(stored_name[0] ? stored_name : name)))
    {
        ret = NTE_NO_MEMORY;
        goto done;
    }
    object->key.keyspec = keyspec;
    object->key.flags = flags & NCRYPT_MACHINE_KEY_FLAG;
    object->key.finalized = TRUE;

    set_object_property(object, NCRYPT_NAME_PROPERTY, (const BYTE *)object->key.name,
                        (wcslen(object->key.name) + 1) * sizeof(WCHAR));
    set_object_property(object, NCRYPT_UNIQUE_NAME_PROPERTY, (const BYTE *)object->key.name,
                        (wcslen(object->key.name) + 1) * sizeof(WCHAR));
    set_object_property(object, NCRYPT_EXPORT_POLICY_PROPERTY, (const BYTE *)&hdr.export_policy,
                        sizeof(hdr.export_policy));
    set_object_property(object, NCRYPT_KEY_USAGE_PROPERTY, (const BYTE *)&hdr.key_usage, sizeof(hdr.key_usage));
    dw_value = hdr.key_flags & NCRYPT_MACHINE_KEY_FLAG;
    set_object_property(object, NCRYPT_KEY_TYPE_PROPERTY, (const BYTE *)&dw_value, sizeof(dw_value));

    *out_object = object;
    object = NULL;
    ret = ERROR_SUCCESS;

done:
    if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
    if (blob)
    {
        SecureZeroMemory(blob, hdr.blob_len);
        free(blob);
    }
    free(blob_type);
    free(stored_name);
    if (object)
    {
        if (object->key.bcrypt_key) BCryptDestroyKey(object->key.bcrypt_key);
        free_object_memory(object);
    }
    return ret;
}

SECURITY_STATUS WINAPI NCryptCreatePersistedKey(NCRYPT_PROV_HANDLE provider, NCRYPT_KEY_HANDLE *key,
                                                const WCHAR *algid, const WCHAR *name, DWORD keyspec, DWORD flags)
{
    const struct algorithm_info *info, *curve_info;
    struct object *object;
    DWORD default_bitlen;
    NTSTATUS status;

    TRACE("(%#Ix, %p, %s, %s, %#lx, %#lx)\n", provider, key, wine_dbgstr_w(algid),
          wine_dbgstr_w(name), keyspec, flags);

    if (!get_provider_object(provider)) return NTE_INVALID_HANDLE;
    if (!algid) return HRESULT_FROM_WIN32(RPC_X_NULL_REF_POINTER);
    if (!key) return NTE_INVALID_PARAMETER;
    if (name && !name[0]) return NTE_INVALID_PARAMETER;

    if (name && !(flags & NCRYPT_OVERWRITE_KEY_FLAG) && persisted_key_exists(name, keyspec, flags))
        return NTE_EXISTS;

    info = find_alg_by_name(algid);
    if (!info || !(info->flags & ALG_FLAG_CAN_CREATE_KEY))
    {
        FIXME("Algorithm not handled %s\n", wine_dbgstr_w(algid));
        return NTE_NOT_SUPPORTED;
    }

    curve_info = find_alg_by_id(info->default_curve);
    if (!curve_info || !curve_info->bcrypt_alg)
    {
        FIXME("Algorithm not handled %s\n", wine_dbgstr_w(algid));
        return NTE_NOT_SUPPORTED;
    }

    if (!(object = create_key_object(info->algid, provider)))
    {
        ERR("Error allocating memory\n");
        return NTE_NO_MEMORY;
    }

    default_bitlen = info->lengths.dwDefaultLength;
    status = BCryptGenerateKeyPair(curve_info->bcrypt_alg, &object->key.bcrypt_key, default_bitlen, 0);
    if (status != STATUS_SUCCESS)
    {
        ERR("Error generating key pair %#lx\n", status);
        free_object_memory(object);
        return map_ntstatus(status);
    }

    if (info->flags & ALG_FLAG_VARIABLE_KEY_LEN)
    {
        set_object_property(object, NCRYPT_LENGTH_PROPERTY, (const BYTE *)&default_bitlen, sizeof(default_bitlen));
        set_object_property(object, BCRYPT_PUBLIC_KEY_LENGTH, (const BYTE *)&default_bitlen, sizeof(default_bitlen));
    }

    object->key.keyspec = keyspec;
    object->key.flags = flags;
    object->key.finalized = FALSE;

    if (flags & NCRYPT_MACHINE_KEY_FLAG)
    {
        DWORD key_type = NCRYPT_MACHINE_KEY_FLAG;
        set_object_property(object, NCRYPT_KEY_TYPE_PROPERTY, (const BYTE *)&key_type, sizeof(key_type));
    }

    if (name)
    {
        if (!(object->key.name = wcsdup(name)))
        {
            BCryptDestroyKey(object->key.bcrypt_key);
            free_object_memory(object);
            return NTE_NO_MEMORY;
        }
        set_object_property(object, NCRYPT_NAME_PROPERTY, (const BYTE *)name, (wcslen(name) + 1) * sizeof(WCHAR));
        set_object_property(object, NCRYPT_UNIQUE_NAME_PROPERTY, (const BYTE *)name,
                            (wcslen(name) + 1) * sizeof(WCHAR));
    }

    *key = (NCRYPT_KEY_HANDLE)object;
    return ERROR_SUCCESS;
}

SECURITY_STATUS WINAPI NCryptDecrypt(NCRYPT_KEY_HANDLE key, BYTE *input, DWORD insize, void *padding,
                                     BYTE *output, DWORD outsize, DWORD *result, DWORD flags)
{
    FIXME("(%#Ix, %p, %lu, %p, %p, %lu, %p, %#lx): stub\n", key, input, insize, padding,
          output, outsize, result, flags);
    return NTE_NOT_SUPPORTED;
}

SECURITY_STATUS WINAPI NCryptDeleteKey(NCRYPT_KEY_HANDLE key, DWORD flags)
{
    struct object *object = get_key_object(key);
    SECURITY_STATUS ret = ERROR_SUCCESS;

    TRACE("(%#Ix, %#lx)\n", key, flags);
    if (flags & ~NCRYPT_SILENT_FLAG) FIXME("flags %#lx not supported\n", flags);

    if (!object) return NTE_INVALID_HANDLE;

    if (object->key.name)
    {
        WCHAR path[MAX_PATH];
        if (build_key_file_path(object->key.name, object->key.keyspec, object->key.flags,
                                path, ARRAY_SIZE(path), NULL, 0, FALSE))
        {
            if (!DeleteFileW(path))
            {
                DWORD err = GetLastError();
                if (err != ERROR_FILE_NOT_FOUND && err != ERROR_PATH_NOT_FOUND)
                    WARN("DeleteFileW(%s) failed: %lu\n", wine_dbgstr_w(path), err);
            }
        }
    }

    if (object->key.bcrypt_key)
        ret = map_ntstatus(BCryptDestroyKey(object->key.bcrypt_key));
    free_object_memory(object);
    return ret;
}

SECURITY_STATUS WINAPI NCryptDeriveKey(NCRYPT_SECRET_HANDLE shared_secret, const WCHAR *kdf,
                                       NCryptBufferDesc *params, BYTE *derived_key, DWORD derived_key_len,
                                       DWORD *result, DWORD flags)
{
    struct object *secret = get_secret_object(shared_secret);

    TRACE("(%#Ix, %s, %p, %p, %lu, %p, %#lx)\n", shared_secret, wine_dbgstr_w(kdf), params,
          derived_key, derived_key_len, result, flags);

    if (!secret) return NTE_INVALID_HANDLE;
    if (!kdf || !result) return NTE_INVALID_PARAMETER;
    if (flags & NCRYPT_SILENT_FLAG) FIXME("Silent flag not implemented\n");

    return map_ntstatus(BCryptDeriveKey(secret->secret.bcrypt_secret, kdf, (BCryptBufferDesc *)params,
                                        derived_key, derived_key_len, result, flags & ~NCRYPT_SILENT_FLAG));
}

SECURITY_STATUS WINAPI NCryptEncrypt(NCRYPT_KEY_HANDLE key, BYTE *input, DWORD insize, void *padding,
                                     BYTE *output, DWORD outsize, DWORD *result, DWORD flags)
{
    struct object *key_object = get_key_object(key);

    TRACE("(%#Ix, %p, %lu, %p, %p, %lu, %p, %#lx)\n", key, input, insize, padding,
          output, outsize, result, flags);

    if (flags & ~(NCRYPT_NO_PADDING_FLAG | NCRYPT_PAD_OAEP_FLAG
                | NCRYPT_PAD_PKCS1_FLAG | NCRYPT_SILENT_FLAG))
    {
        FIXME("Flags %lx not supported\n", flags);
        return NTE_BAD_FLAGS;
    }

    if (flags & NCRYPT_NO_PADDING_FLAG || flags & NCRYPT_PAD_OAEP_FLAG)
    {
        FIXME("No padding and oaep padding not supported\n");
        return NTE_NOT_SUPPORTED;
    }

    if (!key_object) return NTE_INVALID_HANDLE;

    return map_ntstatus(BCryptEncrypt(key_object->key.bcrypt_key, input, insize, padding,
                                      NULL, 0, output, outsize, result, flags));
}

SECURITY_STATUS WINAPI NCryptEnumAlgorithms(NCRYPT_PROV_HANDLE provider, DWORD alg_ops,
                                            DWORD *alg_count, NCryptAlgorithmName **alg_list, DWORD flags)
{
    static const DWORD valid_ops = BCRYPT_CIPHER_OPERATION | BCRYPT_HASH_OPERATION |
                                   BCRYPT_ASYMMETRIC_ENCRYPTION_OPERATION |
                                   BCRYPT_SECRET_AGREEMENT_OPERATION |
                                   BCRYPT_SIGNATURE_OPERATION | BCRYPT_RNG_OPERATION |
                                   BCRYPT_KEY_DERIVATION_OPERATION;
    NCryptAlgorithmName *list;
    unsigned int i;
    DWORD count = 0, idx = 0;

    TRACE("(%#Ix, %#lx, %p, %p, %#lx)\n", provider, alg_ops, alg_count, alg_list, flags);

    if (!get_provider_object(provider)) return NTE_INVALID_HANDLE;
    if (!alg_count || !alg_list) return NTE_INVALID_PARAMETER;
    if (flags & ~NCRYPT_SILENT_FLAG) return NTE_BAD_FLAGS;
    if (alg_ops & ~valid_ops) return NTE_INVALID_PARAMETER;

    for (i = 0; i < ARRAY_SIZE(algorithm_table); i++)
    {
        if (!(algorithm_table[i].flags & ALG_FLAG_KSP_SUPPORTED)) continue;
        if (!alg_ops || (algorithm_table[i].alg_ops & alg_ops)) count++;
    }

    if (!count)
    {
        *alg_count = 0;
        *alg_list = NULL;
        return ERROR_SUCCESS;
    }

    if (!(list = calloc(count, sizeof(*list)))) return NTE_NO_MEMORY;

    for (i = 0; i < ARRAY_SIZE(algorithm_table); i++)
    {
        if (!(algorithm_table[i].flags & ALG_FLAG_KSP_SUPPORTED)) continue;
        if (alg_ops && !(algorithm_table[i].alg_ops & alg_ops)) continue;
        list[idx].pszName = (WCHAR *)algorithm_table[i].name;
        list[idx].dwClass = algorithm_table[i].alg_class;
        list[idx].dwAlgOperations = algorithm_table[i].alg_ops;
        list[idx].dwFlags = 0;
        idx++;
    }

    *alg_count = count;
    *alg_list = list;
    return ERROR_SUCCESS;
}

SECURITY_STATUS WINAPI NCryptEnumKeys(NCRYPT_PROV_HANDLE provider, const WCHAR *scope,
                                      NCryptKeyName **key_name, PVOID *enum_state, DWORD flags)
{
    FIXME("(%#Ix, %p, %p, %p, %#lx): stub\n", provider, scope, key_name, enum_state, flags);
    return NTE_NOT_SUPPORTED;
}

SECURITY_STATUS WINAPI NCryptFinalizeKey(NCRYPT_KEY_HANDLE handle, DWORD flags)
{
    struct object *object = get_key_object(handle);
    const struct algorithm_info *info;
    struct object_property *prop;
    DWORD key_length;
    NTSTATUS status;

    TRACE("(%#Ix, %#lx)\n", handle, flags);

    if (!object || object->key.finalized) return NTE_INVALID_HANDLE;

    info = find_alg_by_id(object->key.algid);
    if (!info) return NTE_NOT_SUPPORTED;

    if (info->flags & ALG_FLAG_VARIABLE_KEY_LEN)
    {
        if (!(prop = get_object_property(object, NCRYPT_LENGTH_PROPERTY))) return NTE_INVALID_HANDLE;
        key_length = *(DWORD *)prop->value;
        status = BCryptSetProperty(object->key.bcrypt_key, BCRYPT_KEY_LENGTH, (UCHAR *)&key_length, sizeof(key_length), 0);
        if (status != STATUS_SUCCESS)
        {
            ERR("Error setting key length property\n");
            return map_ntstatus(status);
        }

        status = BCryptFinalizeKeyPair(object->key.bcrypt_key, 0);
        if (status != STATUS_SUCCESS)
        {
            ERR("Error finalizing key pair\n");
            return map_ntstatus(status);
        }

        update_variable_length_properties(object, object->key.algid, key_length);
    }
    else if (info->flags & ALG_FLAG_ECC)
    {
        if ((info->flags & ALG_FLAG_GENERIC_ECC) && object->key.bcrypt_algid != object->key.curve_algid)
        {
            const struct algorithm_info *curve_info = find_alg_by_id(object->key.curve_algid);
            BCRYPT_KEY_HANDLE new_key = NULL;

            if (!curve_info || !curve_info->bcrypt_alg) return NTE_NOT_SUPPORTED;
            status = BCryptGenerateKeyPair(curve_info->bcrypt_alg, &new_key, curve_info->lengths.dwDefaultLength, 0);
            if (status != STATUS_SUCCESS)
            {
                ERR("Error regenerating ECC key pair for curve %u: %#lx\n", object->key.curve_algid, status);
                return map_ntstatus(status);
            }
            BCryptDestroyKey(object->key.bcrypt_key);
            object->key.bcrypt_key = new_key;
            object->key.bcrypt_algid = object->key.curve_algid;
        }

        status = BCryptFinalizeKeyPair(object->key.bcrypt_key, 0);
        if (status != STATUS_SUCCESS)
        {
            ERR("Error finalizing ECC key pair: %#lx\n", status);
            return map_ntstatus(status);
        }
    }
    else
    {
        return NTE_NOT_SUPPORTED;
    }

    object->key.finalized = TRUE;

    if (object->key.name)
    {
        SECURITY_STATUS persist_ret = persist_key_to_disk(object);
        if (persist_ret != ERROR_SUCCESS) return persist_ret;
    }

    return ERROR_SUCCESS;
}

SECURITY_STATUS WINAPI NCryptFreeBuffer(PVOID buf)
{
    TRACE("(%p)\n", buf);
    free(buf);
    return ERROR_SUCCESS;
}

static SECURITY_STATUS free_key_object(struct key *key)
{
    return map_ntstatus(BCryptDestroyKey(key->bcrypt_key));
}

static SECURITY_STATUS free_secret_object(struct secret *secret)
{
    return map_ntstatus(BCryptDestroySecret(secret->bcrypt_secret));
}

SECURITY_STATUS WINAPI NCryptFreeObject(NCRYPT_HANDLE handle)
{
    struct object *object = get_object(handle);
    SECURITY_STATUS ret = ERROR_SUCCESS;

    TRACE("(%#Ix)\n", handle);

    if (!object)
    {
        WARN("invalid handle %#Ix\n", handle);
        return NTE_INVALID_HANDLE;
    }

    switch (object->type)
    {
    case KEY:
        if ((ret = free_key_object(&object->key))) return ret;
        break;

    case STORAGE_PROVIDER:
        break;

    case SECRET:
        if ((ret = free_secret_object(&object->secret))) return ret;
        break;

    default:
        WARN("invalid handle %#Ix\n", handle);
        return NTE_INVALID_HANDLE;
    }

    free_object_memory(object);
    return ret;
}

SECURITY_STATUS WINAPI NCryptGetProperty(NCRYPT_HANDLE handle, const WCHAR *name, BYTE *output,
                                         DWORD outsize, DWORD *result, DWORD flags)
{
    struct object *object = get_object(handle);
    const struct object_property *property;

    TRACE("(%#Ix, %s, %p, %lu, %p, %#lx)\n", handle, wine_dbgstr_w(name), output, outsize, result, flags);
    if (flags & ~(NCRYPT_SILENT_FLAG | NCRYPT_PERSIST_ONLY_FLAG))
        FIXME("flags %#lx not supported\n", flags);

    if (!object) return NTE_INVALID_HANDLE;
    if (!name || !result) return NTE_INVALID_PARAMETER;

    if (object->type == KEY && object->key.algid == DH && !lstrcmpW(name, BCRYPT_DH_PARAMETERS))
    {
        return map_ntstatus(BCryptGetProperty(object->key.bcrypt_key, BCRYPT_DH_PARAMETERS,
                                              output, outsize, result, 0));
    }

    if (!(property = get_object_property(object, name))) return NTE_INVALID_PARAMETER;

    *result = property->value_size;
    if (!output) return ERROR_SUCCESS;
    if (outsize < property->value_size) return NTE_BUFFER_TOO_SMALL;

    if (property->value_size)
        memcpy(output, property->value, property->value_size);
    return ERROR_SUCCESS;
}

SECURITY_STATUS WINAPI NCryptImportKey(NCRYPT_PROV_HANDLE provider, NCRYPT_KEY_HANDLE decrypt_key,
                                       const WCHAR *type, NCryptBufferDesc *params, NCRYPT_KEY_HANDLE *handle,
                                       BYTE *data, DWORD datasize, DWORD flags)
{
    BCRYPT_KEY_BLOB *header = (BCRYPT_KEY_BLOB *)data;
    const struct blob_magic_info *magic_info;
    const struct algorithm_info *alg_info;
    const WCHAR *import_type = type;
    struct object *object;
    NTSTATUS status;

    TRACE("(%#Ix, %#Ix, %s, %p, %p, %p, %lu, %#lx)\n", provider, decrypt_key, wine_dbgstr_w(type),
          params, handle, data, datasize, flags);

    if (!get_provider_object(provider)) return NTE_INVALID_HANDLE;
    if (!type || !handle || !data || datasize < sizeof(*header)) return NTE_INVALID_PARAMETER;

    if (decrypt_key)
    {
        FIXME("Key blob decryption not implemented\n");
        return NTE_NOT_SUPPORTED;
    }
    if (params)
    {
        FIXME("Parameter information not implemented\n");
        return NTE_NOT_SUPPORTED;
    }
    if (flags & ~(NCRYPT_SILENT_FLAG | NCRYPT_MACHINE_KEY_FLAG | NCRYPT_OVERWRITE_KEY_FLAG | NCRYPT_DO_NOT_FINALIZE_FLAG))
    {
        WARN("Invalid flags %#lx\n", flags);
        return NTE_BAD_FLAGS;
    }
    if (flags & NCRYPT_SILENT_FLAG)
        FIXME("Silent flag not implemented\n");

    magic_info = find_blob_magic(header->Magic);
    if (!magic_info)
    {
        FIXME("Unhandled key magic %#lx\n", header->Magic);
        return NTE_INVALID_PARAMETER;
    }

    if (datasize < magic_info->min_size) return NTE_INVALID_PARAMETER;

    alg_info = find_alg_by_id(magic_info->algid);
    if (!alg_info || !alg_info->import_alg) return NTE_NOT_SUPPORTED;

    if (!wcscmp(type, BCRYPT_PUBLIC_KEY_BLOB) || !wcscmp(type, BCRYPT_PRIVATE_KEY_BLOB))
        import_type = magic_info->default_blob_type;

    if (!(object = create_key_object(alg_info->algid, provider)))
    {
        ERR("Error allocating memory\n");
        return NTE_NO_MEMORY;
    }

    status = BCryptImportKeyPair(alg_info->import_alg, NULL, import_type, &object->key.bcrypt_key, data, datasize, 0);
    if (status != STATUS_SUCCESS)
    {
        WARN("Error importing key pair %#lx\n", status);
        free_object_memory(object);
        return map_ntstatus(status);
    }

    object->key.finalized = TRUE;

    if (alg_info->algid == RSA)
    {
        BCRYPT_RSAKEY_BLOB *rsablob = (BCRYPT_RSAKEY_BLOB *)data;
        set_object_property(object, NCRYPT_LENGTH_PROPERTY, (const BYTE *)&rsablob->BitLength, sizeof(rsablob->BitLength));
        set_object_property(object, BCRYPT_PUBLIC_KEY_LENGTH, (const BYTE *)&rsablob->BitLength, sizeof(rsablob->BitLength));
    }
    else if (alg_info->algid == DSA)
    {
        BCRYPT_DSA_KEY_BLOB *dsablob = (BCRYPT_DSA_KEY_BLOB *)data;
        update_variable_length_properties(object, DSA, dsablob->cbKey * 8);
    }
    else if (alg_info->algid == DH)
    {
        BCRYPT_DH_KEY_BLOB *dhblob = (BCRYPT_DH_KEY_BLOB *)data;
        update_variable_length_properties(object, DH, dhblob->cbKey * 8);
    }

    *handle = (NCRYPT_KEY_HANDLE)object;
    return ERROR_SUCCESS;
}

SECURITY_STATUS WINAPI NCryptExportKey(NCRYPT_KEY_HANDLE key, NCRYPT_KEY_HANDLE encrypt_key, const WCHAR *type,
                                       NCryptBufferDesc *params, BYTE *output, DWORD output_len, DWORD *ret_len,
                                       DWORD flags)
{
    struct object *object = get_key_object(key);
    const struct algorithm_info *info;
    const WCHAR *export_type = type;
    NTSTATUS status;

    TRACE("(%#Ix, %#Ix, %s, %p, %p, %lu, %p, %#lx)\n", key, encrypt_key, wine_dbgstr_w(type), params, output,
          output_len, ret_len, flags);

    if (!object) return NTE_INVALID_HANDLE;
    if (!type || !ret_len) return NTE_INVALID_PARAMETER;

    if (encrypt_key)
    {
        FIXME("Key blob encryption not implemented\n");
        return NTE_NOT_SUPPORTED;
    }
    if (params)
    {
        FIXME("Parameter information not implemented\n");
        return NTE_NOT_SUPPORTED;
    }
    if (flags == NCRYPT_SILENT_FLAG)
    {
        FIXME("Silent flag not implemented\n");
    }

    info = find_alg_by_id(object->key.algid);
    if (info)
    {
        if (!wcscmp(type, BCRYPT_PUBLIC_KEY_BLOB) && info->public_blob_type)
            export_type = info->public_blob_type;
        else if (!wcscmp(type, BCRYPT_PRIVATE_KEY_BLOB) && info->private_blob_type)
            export_type = info->private_blob_type;
    }

    status = BCryptExportKey(object->key.bcrypt_key, NULL, export_type, output, output_len, ret_len, 0);
    if (status == STATUS_SUCCESS && output && output_len < *ret_len)
        return NTE_BUFFER_TOO_SMALL;
    return map_ntstatus(status);
}

SECURITY_STATUS WINAPI NCryptIsAlgSupported(NCRYPT_PROV_HANDLE provider, const WCHAR *algid, DWORD flags)
{
    const struct algorithm_info *info;

    TRACE("(%#Ix, %s, %#lx)\n", provider, wine_dbgstr_w(algid), flags);

    if (!get_provider_object(provider)) return NTE_INVALID_HANDLE;
    if (!algid) return HRESULT_FROM_WIN32(RPC_X_NULL_REF_POINTER);
    if (flags == NCRYPT_SILENT_FLAG)
    {
        FIXME("Silent flag not implemented\n");
    }
    else if (flags)
    {
        WARN("Invalid flags %#lx\n", flags);
        return NTE_BAD_FLAGS;
    }

    info = find_alg_by_name(algid);
    if (info && (info->flags & ALG_FLAG_KSP_SUPPORTED))
        return ERROR_SUCCESS;

    return NTE_NOT_SUPPORTED;
}

BOOL WINAPI NCryptIsKeyHandle(NCRYPT_KEY_HANDLE hKey)
{
    TRACE("(%#Ix)\n", hKey);
    return get_key_object(hKey) != NULL;
}

SECURITY_STATUS WINAPI NCryptOpenKey(NCRYPT_PROV_HANDLE provider, NCRYPT_KEY_HANDLE *key,
                                     const WCHAR *name, DWORD keyspec, DWORD flags)
{
    struct object *object = NULL;
    SECURITY_STATUS ret;

    TRACE("(%#Ix, %p, %s, %#lx, %#lx)\n", provider, key, wine_dbgstr_w(name), keyspec, flags);

    if (!get_provider_object(provider)) return NTE_INVALID_HANDLE;
    if (!key || !name || !name[0]) return NTE_INVALID_PARAMETER;
    if (flags & ~(NCRYPT_MACHINE_KEY_FLAG | NCRYPT_SILENT_FLAG | NCRYPT_DO_NOT_FINALIZE_FLAG))
        FIXME("flags %#lx not supported\n", flags);

    ret = load_persisted_key(provider, name, keyspec, flags, &object);
    if (ret != ERROR_SUCCESS) return ret;

    *key = (NCRYPT_KEY_HANDLE)object;
    return ERROR_SUCCESS;
}

SECURITY_STATUS WINAPI NCryptOpenStorageProvider(NCRYPT_PROV_HANDLE *provider, const WCHAR *name, DWORD flags)
{
    struct object *object;

    if (!name || !lstrcmpiW(name, MS_KEY_STORAGE_PROVIDER))
        TRACE("(%p, %s, %#lx)\n", provider, wine_dbgstr_w(name), flags);
    else
        FIXME("(%p, %s, %#lx): stub\n", provider, wine_dbgstr_w(name), flags);

    if (!provider) return NTE_INVALID_PARAMETER;

    if (!(object = allocate_object(STORAGE_PROVIDER)))
    {
        ERR("Error allocating memory.\n");
        return NTE_NO_MEMORY;
    }
    *provider = (NCRYPT_PROV_HANDLE)object;
    return ERROR_SUCCESS;
}

SECURITY_STATUS WINAPI NCryptSecretAgreement(NCRYPT_KEY_HANDLE privkey, NCRYPT_KEY_HANDLE pubkey,
                                             NCRYPT_SECRET_HANDLE *agreed_secret, DWORD flags)
{
    struct object *priv_obj = get_key_object(privkey);
    struct object *pub_obj = get_key_object(pubkey);
    struct object *secret;
    NTSTATUS status;

    TRACE("(%#Ix, %#Ix, %p, %#lx)\n", privkey, pubkey, agreed_secret, flags);

    if (!priv_obj || !pub_obj) return NTE_INVALID_HANDLE;
    if (!agreed_secret) return NTE_INVALID_PARAMETER;
    if (flags & ~NCRYPT_SILENT_FLAG) return NTE_BAD_FLAGS;
    if (flags & NCRYPT_SILENT_FLAG) FIXME("Silent flag not implemented\n");

    if (!(secret = allocate_object(SECRET)))
    {
        ERR("Error allocating memory.\n");
        return NTE_NO_MEMORY;
    }

    status = BCryptSecretAgreement(priv_obj->key.bcrypt_key, pub_obj->key.bcrypt_key,
                                   &secret->secret.bcrypt_secret, flags & ~NCRYPT_SILENT_FLAG);
    if (status != STATUS_SUCCESS)
    {
        free_object_memory(secret);
        return map_ntstatus(status);
    }

    *agreed_secret = (NCRYPT_SECRET_HANDLE)secret;
    return ERROR_SUCCESS;
}

SECURITY_STATUS WINAPI NCryptSetProperty(NCRYPT_HANDLE handle, const WCHAR *name, BYTE *input, DWORD insize, DWORD flags)
{
    struct object *object = get_object(handle);
    const struct algorithm_info *info;

    TRACE("(%#Ix, %s, %p, %lu, %#lx)\n", handle, wine_dbgstr_w(name), input, insize, flags);
    if (flags & ~(NCRYPT_PERSIST_FLAG | NCRYPT_SILENT_FLAG))
        FIXME("flags %#lx not supported\n", flags);

    if (!object) return NTE_INVALID_HANDLE;
    if (!name) return NTE_INVALID_PARAMETER;

    if (object->type == KEY && !object->key.finalized)
    {
        info = find_alg_by_id(object->key.algid);
        if (info && (info->flags & ALG_FLAG_GENERIC_ECC))
        {
            if (!lstrcmpW(name, NCRYPT_LENGTH_PROPERTY))
            {
                enum algid curve;
                if (!input || insize != sizeof(DWORD)
                    || !resolve_ecc_curve_by_bitlen(object->key.algid, *(DWORD *)input, &curve))
                    return NTE_INVALID_PARAMETER;
                update_ecc_curve_properties(object, curve);
                return ERROR_SUCCESS;
            }
            if (!lstrcmpW(name, NCRYPT_ECC_CURVE_NAME_PROPERTY))
            {
                WCHAR curve_buf[64];
                enum algid curve;
                DWORD nchars;

                if (!input || insize < sizeof(WCHAR) || (insize % sizeof(WCHAR)))
                    return NTE_INVALID_PARAMETER;
                nchars = insize / sizeof(WCHAR);
                if (nchars >= ARRAY_SIZE(curve_buf))
                    return NTE_NOT_SUPPORTED;
                memcpy(curve_buf, input, insize);
                curve_buf[nchars] = 0;
                if (!resolve_ecc_curve_by_name(object->key.algid, curve_buf, &curve))
                    return NTE_NOT_SUPPORTED;
                update_ecc_curve_properties(object, curve);
                return set_object_property(object, name, input, insize);
            }
        }
        else if (object->key.algid == DH && !lstrcmpW(name, BCRYPT_DH_PARAMETERS))
        {
            NTSTATUS status = BCryptSetProperty(object->key.bcrypt_key, BCRYPT_DH_PARAMETERS, input, insize, 0);
            if (status != STATUS_SUCCESS) return map_ntstatus(status);
            return set_object_property(object, name, input, insize);
        }
    }

    return set_object_property(object, name, input, insize);
}

SECURITY_STATUS WINAPI NCryptSignHash(NCRYPT_KEY_HANDLE handle, void *padding, BYTE *value, DWORD value_len,
                                      BYTE *sig, DWORD sig_len, DWORD *ret_len, DWORD flags)
{
    struct object *object = get_key_object(handle);
    const struct algorithm_info *curve_info;
    NTSTATUS status;

    TRACE("(%#Ix, %p, %p, %lu, %p, %lu, %#lx)\n", handle, padding, value, value_len, sig, sig_len, flags);
    if (flags & NCRYPT_SILENT_FLAG) FIXME("Silent flag not implemented\n");

    if (!object) return NTE_INVALID_HANDLE;
    if (!value || !value_len || !ret_len) return NTE_INVALID_PARAMETER;

    status = BCryptSignHash(object->key.bcrypt_key, padding, value, value_len, sig, sig_len,
                            ret_len, flags & ~NCRYPT_SILENT_FLAG);
    if (status == STATUS_SUCCESS && !sig)
    {
        curve_info = find_alg_by_id(object->key.curve_algid);
        if (curve_info && ((curve_info->flags & ALG_FLAG_ECC) || object->key.algid == DSA) && curve_info->sig_len)
            *ret_len = curve_info->sig_len;
    }
    return map_ntstatus(status);
}

SECURITY_STATUS WINAPI NCryptVerifySignature(NCRYPT_KEY_HANDLE handle, void *padding, BYTE *hash, DWORD hash_size,
                                             BYTE *signature, DWORD signature_size, DWORD flags)
{
    struct object *key_object = get_key_object(handle);

    TRACE("(%#Ix, %p, %p, %lu, %p, %lu, %#lx)\n", handle, padding, hash, hash_size, signature,
          signature_size, flags);

    if (!hash_size || !signature_size) return NTE_INVALID_PARAMETER;
    if (!hash || !signature) return HRESULT_FROM_WIN32(RPC_X_NULL_REF_POINTER);
    if (!key_object) return NTE_INVALID_HANDLE;

    if (key_object->key.algid < RSA)
    {
        FIXME("Symmetric keys not supported.\n");
        return NTE_NOT_SUPPORTED;
    }

    return map_ntstatus(BCryptVerifySignature(key_object->key.bcrypt_key, padding, hash, hash_size, signature,
                                              signature_size, flags & ~NCRYPT_SILENT_FLAG));
}
