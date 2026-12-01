/* WARNING: do not edit! */
/*
 * Hand maintained by fibjs.  OpenSSL generates one dso_conf.h per build
 * target; the pruned tree is shared by every target, so the platform has to
 * be selected at compile time instead.
 *
 * Dynamic modules are disabled (no-module), so DSO_EXTENSION is only used by
 * code that fibjs never loads; ".so" is the fallback value.
 *
 * Copyright 2016-2021 The OpenSSL Project Authors. All Rights Reserved.
 *
 * Licensed under the Apache License 2.0 (the "License").  You may not use
 * this file except in compliance with the License.  You can obtain a copy
 * in the file LICENSE in the source distribution or at
 * https://www.openssl.org/source/license.html
 */

#ifndef OSSL_CRYPTO_DSO_CONF_H
# define OSSL_CRYPTO_DSO_CONF_H
# pragma once

#ifdef _WIN32
# define DSO_WIN32
# define DSO_EXTENSION ".dll"
#else
# define DSO_DLFCN
# define HAVE_DLFCN_H
# define DSO_EXTENSION ".so"
#endif

#endif
