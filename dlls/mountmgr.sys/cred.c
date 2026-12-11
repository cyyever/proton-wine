/*
 * Mount manager macOS credentials support
 *
 * Copyright 2020 Hans Leidekker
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

#if 0
#pragma makedep unix
#endif

#include "config.h"

#include <stdarg.h>
#include <stdlib.h>

#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
#define LoadResource mac_LoadResource
#define GetCurrentThread mac_GetCurrentThread
#include <CoreServices/CoreServices.h>
#include <Security/Security.h>
#undef LoadResource
#undef GetCurrentThread
#endif

#include "mountmgr.h"
#include "unixlib.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(mountmgr);

#ifdef __APPLE__

#define TICKSPERSEC        10000000
#define SECSPERDAY         86400
/* 1601 to 1970 is 369 years plus 89 leap days */
#define SECS_1601_TO_1970  ((369 * 365 + 89) * (ULONGLONG)SECSPERDAY)
#define TICKS_1601_TO_1970 (SECS_1601_TO_1970 * TICKSPERSEC)

/* implementation of Wine extension to use host APIs to find symbol file by GUID */
NTSTATUS query_symbol_file( void *args )
{
    const struct ioctl_params *params = args;
    char *result = params->buff;
    CFStringRef query_cfstring;
    MDQueryRef mdquery;
    const GUID *id = params->buff;
    NTSTATUS status = STATUS_NO_MEMORY;

    if (!(query_cfstring = CFStringCreateWithFormat(kCFAllocatorDefault, NULL,
                                                    CFSTR("com_apple_xcode_dsym_uuids == \"%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X\""),
                                                    id->Data1, id->Data2, id->Data3, id->Data4[0],
                                                    id->Data4[1], id->Data4[2], id->Data4[3], id->Data4[4],
                                                    id->Data4[5], id->Data4[6], id->Data4[7] )))
        return STATUS_NO_MEMORY;

    mdquery = MDQueryCreate(NULL, query_cfstring, NULL, NULL);
    CFRelease(query_cfstring);
    if (!mdquery) return STATUS_NO_MEMORY;

    MDQuerySetMaxCount(mdquery, 1);
    if (MDQueryExecute(mdquery, kMDQuerySynchronous))
    {
        if (MDQueryGetResultCount(mdquery) >= 1)
        {
            MDItemRef item = (MDItemRef)MDQueryGetResultAtIndex(mdquery, 0);
            CFStringRef item_path = MDItemCopyAttribute(item, kMDItemPath);

            if (item_path)
            {
                if (CFStringGetCString( item_path, result, params->outsize, kCFStringEncodingUTF8 ))
                {
                    *params->info = strlen( result ) + 1;
                    status = STATUS_SUCCESS;
                    TRACE("found %s\n", debugstr_a(result));
                }
                else status = STATUS_BUFFER_OVERFLOW;
                CFRelease(item_path);
            }
        }
        else status = STATUS_NO_MORE_ENTRIES;
    }
    CFRelease(mdquery);
    return status;
}

static inline BOOL check_credential_string( const void *buf, ULONG buflen, ULONG size, ULONG offset )
{
    const WCHAR *ptr = buf;
    if (!size || size % sizeof(WCHAR) || offset + size > buflen || ptr[(offset + size) / sizeof(WCHAR) - 1]) return FALSE;
    return TRUE;
}

static WCHAR *cred_umbstowcs( const char *src, ULONG srclen, ULONG *retlen )
{
    WCHAR *ret = malloc( (srclen + 1) * sizeof(WCHAR) );
    if (ret)
    {
        *retlen = ntdll_umbstowcs( src, srclen, ret, srclen );
        ret[*retlen] = 0;
    }
    return ret;
}

static char *cred_wcstoumbs( const WCHAR *src, ULONG srclen, ULONG *retlen )
{
    char *ret = malloc( srclen * 3 + 1 );
    if (ret)
    {
        *retlen = ntdll_wcstoumbs( src, srclen, ret, srclen * 3, FALSE );
        ret[*retlen] = 0;
    }
    return ret;
}

static CFStringRef create_cfstring_utf8( const char *src, ULONG len )
{
    return CFStringCreateWithBytes( kCFAllocatorDefault, (const UInt8 *)src, len,
                                    kCFStringEncodingUTF8, false );
}

static char *cf_copy_utf8( CFTypeRef val, ULONG *retlen )
{
    if (!val) return NULL;
    if (CFGetTypeID( val ) == CFStringGetTypeID())
    {
        CFStringRef str = val;
        CFIndex str_len = CFStringGetLength( str );
        CFIndex max_size = CFStringGetMaximumSizeForEncoding( str_len, kCFStringEncodingUTF8 ) + 1;
        CFIndex used_len = 0;
        char *buf = malloc( max_size );

        if (!buf) return NULL;
        if (str_len)
        {
            CFStringGetBytes( str, CFRangeMake( 0, str_len ), kCFStringEncodingUTF8,
                              0, false, (UInt8 *)buf, max_size - 1, &used_len );
        }
        buf[used_len] = 0;
        *retlen = used_len;
        return buf;
    }
    if (CFGetTypeID( val ) == CFDataGetTypeID())
    {
        CFDataRef data = val;
        CFIndex data_len = CFDataGetLength( data );
        char *buf = malloc( data_len + 1 );

        if (!buf) return NULL;
        if (data_len) memcpy( buf, CFDataGetBytePtr( data ), data_len );
        buf[data_len] = 0;
        *retlen = data_len;
        return buf;
    }
    return NULL;
}

static OSStatus copy_all_credentials( CFArrayRef *out_items )
{
    const void *keys[] = { kSecClass, kSecMatchLimit, kSecReturnAttributes, kSecReturnPersistentRef };
    const void *vals[] = { kSecClassGenericPassword, kSecMatchLimitAll, kCFBooleanTrue, kCFBooleanTrue };
    CFDictionaryRef query;
    CFTypeRef result = NULL;
    OSStatus status;

    *out_items = NULL;
    query = CFDictionaryCreate( kCFAllocatorDefault, keys, vals, ARRAY_SIZE(keys),
                                &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks );
    if (!query) return errSecAllocate;

    status = SecItemCopyMatching( query, &result );
    CFRelease( query );
    if (status != errSecSuccess)
    {
        if (result) CFRelease( result );
        return status;
    }
    if (!result) return errSecItemNotFound;

    if (CFGetTypeID( result ) == CFArrayGetTypeID())
    {
        *out_items = (CFArrayRef)result;
        return errSecSuccess;
    }
    if (CFGetTypeID( result ) == CFDictionaryGetTypeID())
    {
        CFArrayRef arr = CFArrayCreate( kCFAllocatorDefault, &result, 1, &kCFTypeArrayCallBacks );
        CFRelease( result );
        if (!arr) return errSecAllocate;
        *out_items = arr;
        return errSecSuccess;
    }

    CFRelease( result );
    return errSecInternalError;
}

static CFMutableDictionaryRef create_item_match_query( CFDictionaryRef item )
{
    CFMutableDictionaryRef query;
    CFTypeRef persistent_ref, service_val, account_val;

    if (!(query = CFDictionaryCreateMutable( kCFAllocatorDefault, 0,
                                             &kCFTypeDictionaryKeyCallBacks,
                                             &kCFTypeDictionaryValueCallBacks )))
        return NULL;

    CFDictionarySetValue( query, kSecClass, kSecClassGenericPassword );

    persistent_ref = CFDictionaryGetValue( item, kSecValuePersistentRef );
    if (persistent_ref && CFGetTypeID( persistent_ref ) == CFDataGetTypeID())
    {
        CFArrayRef item_list = CFArrayCreate( kCFAllocatorDefault, &persistent_ref, 1, &kCFTypeArrayCallBacks );
        if (!item_list)
        {
            CFRelease( query );
            return NULL;
        }
        CFDictionarySetValue( query, kSecMatchItemList, item_list );
        CFRelease( item_list );
    }
    else
    {
        service_val = CFDictionaryGetValue( item, kSecAttrService );
        account_val = CFDictionaryGetValue( item, kSecAttrAccount );
        if (service_val) CFDictionarySetValue( query, kSecAttrService, service_val );
        if (account_val) CFDictionarySetValue( query, kSecAttrAccount, account_val );
    }

    return query;
}

static OSStatus copy_credential_data( CFDictionaryRef item, BOOL require_password, CFDataRef *out_data )
{
    CFMutableDictionaryRef query;
    CFTypeRef result = NULL;
    OSStatus status;

    *out_data = NULL;
    if (!(query = create_item_match_query( item ))) return errSecAllocate;

    CFDictionarySetValue( query, kSecReturnData, kCFBooleanTrue );
    CFDictionarySetValue( query, kSecMatchLimit, kSecMatchLimitOne );
    if (!require_password)
        CFDictionarySetValue( query, kSecUseAuthenticationUI, kSecUseAuthenticationUISkip );

    status = SecItemCopyMatching( query, &result );
    CFRelease( query );

    if (status == errSecSuccess && result)
    {
        if (CFGetTypeID( result ) == CFDataGetTypeID())
            *out_data = (CFDataRef)result;
        else
            CFRelease( result );
    }
    else if (result)
    {
        CFRelease( result );
    }
    return status;
}

static CFDictionaryRef copy_credential( const WCHAR *name )
{
    CFArrayRef items = NULL;
    CFIndex i, count;
    OSStatus status;

    status = copy_all_credentials( &items );
    if (status != errSecSuccess || !items) return NULL;

    count = CFArrayGetCount( items );
    for (i = 0; i < count; i++)
    {
        CFDictionaryRef dict = CFArrayGetValueAtIndex( items, i );
        CFTypeRef service_val;
        char *service_utf8;
        ULONG service_len, len;
        WCHAR *itemname;

        if (!dict || CFGetTypeID( dict ) != CFDictionaryGetTypeID()) continue;
        service_val = CFDictionaryGetValue( dict, kSecAttrService );
        if (!(service_utf8 = cf_copy_utf8( service_val, &service_len ))) continue;

        itemname = cred_umbstowcs( service_utf8, service_len, &len );
        free( service_utf8 );
        if (!itemname)
        {
            CFRelease( items );
            return NULL;
        }
        if (wcsicmp( itemname, name ))
        {
            free( itemname );
            continue;
        }
        free( itemname );
        CFRetain( dict );
        CFRelease( items );
        return dict;
    }

    CFRelease( items );
    return NULL;
}

static NTSTATUS fill_credential( CFDictionaryRef item, BOOL require_password, void *buf, ULONG data_offset,
                                 ULONG buflen, ULONG *retlen )
{
    struct mountmgr_credential *cred = buf;
    OSStatus status;
    ULONG size, len, attr_len;
    ULONG cred_blob_len = 0;
    const char *cred_blob = "";
    CFDataRef cred_data = NULL;
    CFTypeRef val;
    char *utf8;
    WCHAR *str;

    val = CFDictionaryGetValue( item, kSecAttrAccount );
    if (!(utf8 = cf_copy_utf8( val, &attr_len )))
    {
        WARN( "no kSecAttrAccount for item\n" );
        return STATUS_NOT_FOUND;
    }
    free( utf8 );

    status = copy_credential_data( item, require_password, &cred_data );
    if (status != errSecSuccess)
    {
        if (require_password)
        {
            WARN( "SecItemCopyMatching returned status %d\n", (int)status );
            return STATUS_NOT_FOUND;
        }
        cred_data = NULL;
    }

    if (cred)
    {
        cred->targetname_offset = cred->targetname_size = 0;
        cred->username_offset = cred->username_size = 0;
        cred->comment_offset = cred->comment_size = 0;
        cred->last_written.dwLowDateTime = cred->last_written.dwHighDateTime = 0;
        cred->blob_offset = cred->blob_size = 0;
    }

    *retlen = sizeof(*cred);

    val = CFDictionaryGetValue( item, kSecAttrService );
    if ((utf8 = cf_copy_utf8( val, &attr_len )))
    {
        TRACE( "kSecAttrService: %.*s\n", (int)attr_len, utf8 );
        str = cred_umbstowcs( utf8, attr_len, &len );
        free( utf8 );
        if (str)
        {
            size = (len + 1) * sizeof(WCHAR);
            if (cred && *retlen + size <= buflen)
            {
                cred->targetname_offset = data_offset;
                cred->targetname_size   = size;
                memcpy( (char *)cred + cred->targetname_offset, str, size );
                data_offset += size;
            }
            free( str );
            *retlen += size;
        }
    }

    val = CFDictionaryGetValue( item, kSecAttrAccount );
    if ((utf8 = cf_copy_utf8( val, &attr_len )))
    {
        TRACE( "kSecAttrAccount: %.*s\n", (int)attr_len, utf8 );
        str = cred_umbstowcs( utf8, attr_len, &len );
        free( utf8 );
        if (str)
        {
            size = (len + 1) * sizeof(WCHAR);
            if (cred && *retlen + size <= buflen)
            {
                cred->username_offset = data_offset;
                cred->username_size   = size;
                memcpy( (char *)cred + cred->username_offset, str, size );
                data_offset += size;
            }
            free( str );
            *retlen += size;
        }
    }

    val = CFDictionaryGetValue( item, kSecAttrComment );
    if ((utf8 = cf_copy_utf8( val, &attr_len )))
    {
        TRACE( "kSecAttrComment: %.*s\n", (int)attr_len, utf8 );
        if (attr_len)
        {
            str = cred_umbstowcs( utf8, attr_len, &len );
            if (str)
            {
                size = (len + 1) * sizeof(WCHAR);
                if (cred && *retlen + size <= buflen)
                {
                    cred->comment_offset = data_offset;
                    cred->comment_size   = size;
                    memcpy( (char *)cred + cred->comment_offset, str, size );
                    data_offset += size;
                }
                free( str );
                *retlen += size;
            }
        }
        free( utf8 );
    }

    val = CFDictionaryGetValue( item, kSecAttrCreationDate );
    if (cred && val && CFGetTypeID( val ) == CFDateGetTypeID())
    {
        CFAbsoluteTime abs_time = CFDateGetAbsoluteTime( (CFDateRef)val );
        LONGLONG unix_time = (LONGLONG)(abs_time + kCFAbsoluteTimeIntervalSince1970);
        ULONGLONG ticks = (ULONGLONG)(unix_time * (LONGLONG)TICKSPERSEC + (LONGLONG)TICKS_1601_TO_1970);

        cred->last_written.dwLowDateTime = ticks;
        cred->last_written.dwHighDateTime = ticks >> 32;
    }

    if (cred_data)
    {
        cred_blob = (const char *)CFDataGetBytePtr( cred_data );
        cred_blob_len = CFDataGetLength( cred_data );
    }

    if (!(str = cred_umbstowcs( cred_blob, cred_blob_len, &len )))
    {
        if (cred_data) CFRelease( cred_data );
        return STATUS_NO_MEMORY;
    }
    size = len * sizeof(WCHAR);
    if (cred && *retlen + size <= buflen)
    {
        cred->blob_offset = data_offset;
        cred->blob_size   = size;
        if (size) memcpy( (char *)cred + cred->blob_offset, str, size );
    }
    free( str );
    *retlen += size;

    if (cred_data) CFRelease( cred_data );
    return STATUS_SUCCESS;
}

NTSTATUS read_credential( void *args )
{
    const struct ioctl_params *params = args;
    struct mountmgr_credential *cred = params->buff;
    const WCHAR *targetname;
    CFDictionaryRef item;
    ULONG size;
    NTSTATUS status;

    if (!check_credential_string( params->buff, params->insize, cred->targetname_size, cred->targetname_offset ))
        return STATUS_INVALID_PARAMETER;
    targetname = (const WCHAR *)((const char *)cred + cred->targetname_offset);

    if (!(item = copy_credential( targetname ))) return STATUS_NOT_FOUND;

    status = fill_credential( item, TRUE, cred, sizeof(*cred), params->outsize, &size );
    CFRelease( item );
    if (status != STATUS_SUCCESS) return status;

    *params->info = size;
    return (size > params->outsize) ? STATUS_BUFFER_OVERFLOW : STATUS_SUCCESS;
}

NTSTATUS write_credential( void *args )
{
    const struct ioctl_params *params = args;
    const struct mountmgr_credential *cred = params->buff;
    OSStatus status;
    ULONG len, len_password = 0, len_comment = 0;
    const WCHAR *ptr;
    char *targetname = NULL, *username = NULL, *password = NULL, *comment = NULL;
    CFStringRef cf_targetname = NULL, cf_username = NULL, cf_comment = NULL;
    CFDataRef cf_password = NULL;
    CFMutableDictionaryRef attrs = NULL, query = NULL, update = NULL;
    NTSTATUS ret = STATUS_NO_MEMORY;

    if (!check_credential_string( params->buff, params->insize, cred->targetname_size, cred->targetname_offset ) ||
        !check_credential_string( params->buff, params->insize, cred->username_size, cred->username_offset ) ||
        ((cred->blob_size && cred->blob_size % sizeof(WCHAR)) || cred->blob_offset + cred->blob_size > params->insize) ||
        (cred->comment_size && !check_credential_string( params->buff, params->insize, cred->comment_size, cred->comment_offset )) ||
        sizeof(*cred) + cred->targetname_size + cred->username_size + cred->blob_size + cred->comment_size > params->insize)
    {
        return STATUS_INVALID_PARAMETER;
    }

    ptr = (const WCHAR *)((const char *)cred + cred->targetname_offset);
    if (!(targetname = cred_wcstoumbs( ptr, cred->targetname_size / sizeof(WCHAR), &len ))) goto done;

    ptr = (const WCHAR *)((const char *)cred + cred->username_offset);
    if (!(username = cred_wcstoumbs( ptr, cred->username_size / sizeof(WCHAR), &len ))) goto done;

    if (cred->blob_size)
    {
        ptr = (const WCHAR *)((const char *)cred + cred->blob_offset);
        if (!(password = cred_wcstoumbs( ptr, cred->blob_size / sizeof(WCHAR), &len_password ))) goto done;
    }

    if (cred->comment_size)
    {
        ptr = (const WCHAR *)((const char *)cred + cred->comment_offset);
        if (!(comment = cred_wcstoumbs( ptr, cred->comment_size / sizeof(WCHAR), &len_comment ))) goto done;
        if (len_comment) len_comment--;
    }

    if (!(cf_targetname = create_cfstring_utf8( targetname, strlen(targetname) ))) goto done;
    if (!(cf_username = create_cfstring_utf8( username, strlen(username) ))) goto done;
    if (!(cf_password = CFDataCreate( kCFAllocatorDefault, (const UInt8 *)(password ? password : ""), len_password ))) goto done;
    if (comment && !(cf_comment = create_cfstring_utf8( comment, len_comment ))) goto done;

    if (!(attrs = CFDictionaryCreateMutable( kCFAllocatorDefault, 0,
                                             &kCFTypeDictionaryKeyCallBacks,
                                             &kCFTypeDictionaryValueCallBacks )))
        goto done;

    CFDictionarySetValue( attrs, kSecClass, kSecClassGenericPassword );
    CFDictionarySetValue( attrs, kSecAttrService, cf_targetname );
    CFDictionarySetValue( attrs, kSecAttrAccount, cf_username );
    CFDictionarySetValue( attrs, kSecValueData, cf_password );
    if (cf_comment) CFDictionarySetValue( attrs, kSecAttrComment, cf_comment );

    TRACE( "adding target %s, username %s using Keychain\n", targetname, username );
    status = SecItemAdd( attrs, NULL );
    if (status == errSecDuplicateItem)
    {
        if (!(query = CFDictionaryCreateMutable( kCFAllocatorDefault, 0,
                                                 &kCFTypeDictionaryKeyCallBacks,
                                                 &kCFTypeDictionaryValueCallBacks )) ||
            !(update = CFDictionaryCreateMutable( kCFAllocatorDefault, 0,
                                                  &kCFTypeDictionaryKeyCallBacks,
                                                  &kCFTypeDictionaryValueCallBacks )))
            goto done;

        CFDictionarySetValue( query, kSecClass, kSecClassGenericPassword );
        CFDictionarySetValue( query, kSecAttrService, cf_targetname );
        CFDictionarySetValue( query, kSecAttrAccount, cf_username );

        if (!cred->blob_preserve) CFDictionarySetValue( update, kSecValueData, cf_password );
        if (cf_comment) CFDictionarySetValue( update, kSecAttrComment, cf_comment );

        if (CFDictionaryGetCount( update ))
        {
            status = SecItemUpdate( query, update );
            if (status != errSecSuccess) ERR( "SecItemUpdate returned %d\n", (int)status );
        }
        else status = errSecSuccess;
    }
    else if (status != errSecSuccess)
    {
        ERR( "SecItemAdd returned %d\n", (int)status );
    }

    /* FIXME: set TargetAlias attribute */
    ret = (status == errSecSuccess) ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL;

done:
    if (update) CFRelease( update );
    if (query) CFRelease( query );
    if (attrs) CFRelease( attrs );
    if (cf_comment) CFRelease( cf_comment );
    if (cf_password) CFRelease( cf_password );
    if (cf_username) CFRelease( cf_username );
    if (cf_targetname) CFRelease( cf_targetname );
    free( comment );
    free( password );
    free( username );
    free( targetname );
    return ret;
}

NTSTATUS delete_credential( void *args )
{
    const struct ioctl_params *params = args;
    const struct mountmgr_credential *cred = params->buff;
    const WCHAR *targetname;
    CFDictionaryRef item;
    CFMutableDictionaryRef query;
    OSStatus status;

    if (!check_credential_string( params->buff, params->insize, cred->targetname_size, cred->targetname_offset ))
        return STATUS_INVALID_PARAMETER;
    targetname = (const WCHAR *)((const char *)cred + cred->targetname_offset);

    if (!(item = copy_credential( targetname ))) return STATUS_NOT_FOUND;

    if (!(query = create_item_match_query( item )))
    {
        CFRelease( item );
        return STATUS_NO_MEMORY;
    }

    status = SecItemDelete( query );
    if (status != errSecSuccess) WARN( "SecItemDelete returned status %d\n", (int)status );
    CFRelease( query );
    CFRelease( item );
    return STATUS_SUCCESS;
}

static BOOL match_credential( const char *data, ULONG data_len, const WCHAR *filter )
{
    ULONG len;
    WCHAR *targetname;
    const WCHAR *p;
    BOOL ret;

    if (!*filter) return TRUE;
    if (!(targetname = cred_umbstowcs( data, data_len, &len ))) return FALSE;

    TRACE( "comparing filter %s to target name %s\n", debugstr_w(filter), debugstr_w(targetname) );

    p = wcschr( filter, '*' );
    if (p && !p[1]) ret = !wcsnicmp( filter, targetname, p - filter );
    else ret = !wcsicmp( filter, targetname );
    free( targetname );
    return ret;
}

static NTSTATUS search_credentials( const WCHAR *filter, struct mountmgr_credential_list *list, ULONG *ret_count, ULONG *ret_size )
{
    CFArrayRef items = NULL;
    CFIndex idx, item_count;
    OSStatus status;
    ULONG i = 0;
    ULONG data_offset, data_size = 0, size;
    NTSTATUS ret = STATUS_NOT_FOUND;

    status = copy_all_credentials( &items );
    if (status == errSecItemNotFound)
    {
        if (ret_count) *ret_count = 0;
        if (ret_size) *ret_size = FIELD_OFFSET( struct mountmgr_credential_list, creds[0] );
        return STATUS_NOT_FOUND;
    }
    if (status != errSecSuccess)
    {
        ERR( "SecItemCopyMatching returned status %d\n", (int)status );
        return STATUS_INTERNAL_ERROR;
    }

    item_count = items ? CFArrayGetCount( items ) : 0;
    for (idx = 0; idx < item_count; idx++)
    {
        CFDictionaryRef item = CFArrayGetValueAtIndex( items, idx );
        CFTypeRef service_val;
        char *service_utf8;
        ULONG service_len;
        BOOL match;
        NTSTATUS item_ret;

        if (!item || CFGetTypeID( item ) != CFDictionaryGetTypeID()) continue;
        service_val = CFDictionaryGetValue( item, kSecAttrService );
        if (!(service_utf8 = cf_copy_utf8( service_val, &service_len ))) continue;

        TRACE( "service item: %.*s\n", (int)service_len, service_utf8 );

        match = match_credential( service_utf8, service_len, filter );
        free( service_utf8 );
        if (!match) continue;

        if (!list) item_ret = fill_credential( item, FALSE, NULL, 0, 0, &size );
        else
        {
            if (i >= list->count) break;
            data_offset = FIELD_OFFSET( struct mountmgr_credential_list, creds[list->count] ) -
                          FIELD_OFFSET( struct mountmgr_credential_list, creds[i] ) + data_size;
            item_ret = fill_credential( item, FALSE, &list->creds[i], data_offset, list->size - data_offset, &size );
        }

        if (item_ret == STATUS_NOT_FOUND) continue;
        ret = item_ret;
        if (ret != STATUS_SUCCESS) break;
        data_size += size - sizeof(struct mountmgr_credential);
        i++;
    }

    if (ret_count) *ret_count = i;
    if (ret_size) *ret_size = FIELD_OFFSET( struct mountmgr_credential_list, creds[i] ) + data_size;

    if (items) CFRelease( items );
    return ret;
}

NTSTATUS enumerate_credentials( void *args )
{
    const struct ioctl_params *params = args;
    struct mountmgr_credential_list *list = params->buff;
    WCHAR *filter;
    ULONG size, count;
    NTSTATUS status;

    if (!check_credential_string( params->buff, params->insize, list->filter_size, list->filter_offset ))
        return STATUS_INVALID_PARAMETER;
    if (!(filter = malloc( list->filter_size ))) return STATUS_NO_MEMORY;
    memcpy( filter, (const char *)list + list->filter_offset, list->filter_size );

    if ((status = search_credentials( filter, NULL, &count, &size )) == STATUS_SUCCESS)
    {
        if (size > params->outsize)
        {
            if (size >= sizeof(list->size)) list->size = size;
            *params->info = sizeof(list->size);
            status = STATUS_BUFFER_OVERFLOW;
        }
        else
        {
            list->size  = size;
            list->count = count;
            *params->info = size;
            status = search_credentials( filter, list, NULL, NULL );
        }
    }

    free( filter );
    return status;
}

#else /* __APPLE__ */

NTSTATUS query_symbol_file( void *args )
{
    FIXME( "not supported\n" );
    return STATUS_NOT_SUPPORTED;
}

NTSTATUS read_credential( void *args )
{
    FIXME( "not supported\n" );
    return STATUS_NOT_SUPPORTED;
}

NTSTATUS write_credential( void *args )
{
    FIXME( "not supported\n" );
    return STATUS_NOT_SUPPORTED;
}

NTSTATUS delete_credential( void *args )
{
    FIXME( "not supported\n" );
    return STATUS_NOT_SUPPORTED;
}

NTSTATUS enumerate_credentials( void *args )
{
    FIXME( "not supported\n" );
    return STATUS_NOT_SUPPORTED;
}

#endif /* __APPLE__ */
