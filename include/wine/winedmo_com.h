/*
 * Shared internal COM boilerplate helpers for winedmo-backed MFT/DMO DLLs.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#ifndef __WINE_WINEDMO_COM_H
#define __WINE_WINEDMO_COM_H

#define WINEDMO_DEFINE_CLASS_FACTORY_BASE()                                                   \
static HRESULT WINAPI winedmo_cf_QueryInterface(IClassFactory *iface, REFIID riid, void **out)\
{                                                                                             \
    *out = IsEqualGUID(riid, &IID_IClassFactory) || IsEqualGUID(riid, &IID_IUnknown)          \
           ? iface : NULL;                                                                    \
    return *out ? S_OK : E_NOINTERFACE;                                                       \
}                                                                                             \
static ULONG WINAPI winedmo_cf_AddRef(IClassFactory *iface) { return 2; }                     \
static ULONG WINAPI winedmo_cf_Release(IClassFactory *iface) { return 1; }                    \
static HRESULT WINAPI winedmo_cf_LockServer(IClassFactory *iface, BOOL dolock) { return S_OK; }

#define WINEDMO_DEFINE_CLASS_FACTORY(var_name, create_fn)                                     \
static const IClassFactoryVtbl var_name##_vtbl =                                              \
{                                                                                             \
    winedmo_cf_QueryInterface,                                                                \
    winedmo_cf_AddRef,                                                                        \
    winedmo_cf_Release,                                                                       \
    create_fn,                                                                                \
    winedmo_cf_LockServer,                                                                    \
};                                                                                            \
static IClassFactory var_name = { &var_name##_vtbl }

#define WINEDMO_DEFINE_EXPORTED_CLASS_FACTORY(var_name, create_fn)                            \
static const IClassFactoryVtbl var_name##_vtbl =                                              \
{                                                                                             \
    winedmo_cf_QueryInterface,                                                                \
    winedmo_cf_AddRef,                                                                        \
    winedmo_cf_Release,                                                                       \
    create_fn,                                                                                \
    winedmo_cf_LockServer,                                                                    \
};                                                                                            \
IClassFactory var_name = { &var_name##_vtbl }

#define WINEDMO_DEFINE_PROPERTY_BAG_STUB(struct_name, iface_field, outer_field)               \
static inline struct struct_name *winedmo_pbag_impl(IPropertyBag *iface)                      \
{                                                                                             \
    return CONTAINING_RECORD(iface, struct struct_name, iface_field);                         \
}                                                                                             \
static HRESULT WINAPI winedmo_pbag_QueryInterface(IPropertyBag *iface, REFIID iid, void **out)\
{                                                                                             \
    return IUnknown_QueryInterface(winedmo_pbag_impl(iface)->outer_field, iid, out);          \
}                                                                                             \
static ULONG WINAPI winedmo_pbag_AddRef(IPropertyBag *iface)                                  \
{                                                                                             \
    return IUnknown_AddRef(winedmo_pbag_impl(iface)->outer_field);                            \
}                                                                                             \
static ULONG WINAPI winedmo_pbag_Release(IPropertyBag *iface)                                 \
{                                                                                             \
    return IUnknown_Release(winedmo_pbag_impl(iface)->outer_field);                           \
}                                                                                             \
static HRESULT WINAPI winedmo_pbag_Read(IPropertyBag *iface, const WCHAR *name,               \
        VARIANT *value, IErrorLog *error_log)                                                 \
{                                                                                             \
    return E_NOTIMPL;                                                                         \
}                                                                                             \
static HRESULT WINAPI winedmo_pbag_Write(IPropertyBag *iface, const WCHAR *name,              \
        VARIANT *value)                                                                       \
{                                                                                             \
    return S_OK;                                                                              \
}                                                                                             \
static const IPropertyBagVtbl property_bag_vtbl =                                             \
{                                                                                             \
    winedmo_pbag_QueryInterface,                                                              \
    winedmo_pbag_AddRef,                                                                      \
    winedmo_pbag_Release,                                                                     \
    winedmo_pbag_Read,                                                                        \
    winedmo_pbag_Write,                                                                       \
}

#define WINEDMO_DEFINE_PROPERTY_STORE_STUB(struct_name, iface_field, outer_field)             \
static inline struct struct_name *winedmo_pstore_impl(IPropertyStore *iface)                  \
{                                                                                             \
    return CONTAINING_RECORD(iface, struct struct_name, iface_field);                         \
}                                                                                             \
static HRESULT WINAPI winedmo_pstore_QueryInterface(IPropertyStore *iface, REFIID iid,        \
        void **out)                                                                           \
{                                                                                             \
    return IUnknown_QueryInterface(winedmo_pstore_impl(iface)->outer_field, iid, out);        \
}                                                                                             \
static ULONG WINAPI winedmo_pstore_AddRef(IPropertyStore *iface)                              \
{                                                                                             \
    return IUnknown_AddRef(winedmo_pstore_impl(iface)->outer_field);                          \
}                                                                                             \
static ULONG WINAPI winedmo_pstore_Release(IPropertyStore *iface)                             \
{                                                                                             \
    return IUnknown_Release(winedmo_pstore_impl(iface)->outer_field);                         \
}                                                                                             \
static HRESULT WINAPI winedmo_pstore_GetCount(IPropertyStore *iface, DWORD *count)            \
{                                                                                             \
    return E_NOTIMPL;                                                                         \
}                                                                                             \
static HRESULT WINAPI winedmo_pstore_GetAt(IPropertyStore *iface, DWORD index,                \
        PROPERTYKEY *key)                                                                     \
{                                                                                             \
    return E_NOTIMPL;                                                                         \
}                                                                                             \
static HRESULT WINAPI winedmo_pstore_GetValue(IPropertyStore *iface, REFPROPERTYKEY key,      \
        PROPVARIANT *value)                                                                   \
{                                                                                             \
    return E_NOTIMPL;                                                                         \
}                                                                                             \
static HRESULT WINAPI winedmo_pstore_SetValue(IPropertyStore *iface, REFPROPERTYKEY key,      \
        REFPROPVARIANT value)                                                                 \
{                                                                                             \
    return E_NOTIMPL;                                                                         \
}                                                                                             \
static HRESULT WINAPI winedmo_pstore_Commit(IPropertyStore *iface)                            \
{                                                                                             \
    return E_NOTIMPL;                                                                         \
}                                                                                             \
static const IPropertyStoreVtbl property_store_vtbl =                                         \
{                                                                                             \
    winedmo_pstore_QueryInterface,                                                            \
    winedmo_pstore_AddRef,                                                                    \
    winedmo_pstore_Release,                                                                   \
    winedmo_pstore_GetCount,                                                                  \
    winedmo_pstore_GetAt,                                                                     \
    winedmo_pstore_GetValue,                                                                  \
    winedmo_pstore_SetValue,                                                                  \
    winedmo_pstore_Commit,                                                                    \
}

#endif /* __WINE_WINEDMO_COM_H */
