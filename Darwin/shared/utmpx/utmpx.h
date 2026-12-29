/*
 * Copyright (c) 2005-2009 Apple Inc. All rights reserved.
 *
 * @APPLE_LICENSE_HEADER_START@
 *
 * "Portions Copyright (c) 2004 Apple Computer, Inc.  All Rights
 * Reserved.  This file contains Original Code and/or Modifications of
 * Original Code as defined in and that are subject to the Apple Public
 * Source License Version 1.0 (the 'License').  You may not use this file
 * except in compliance with the License.  Please obtain a copy of the
 * License at http://www.apple.com/publicsource and read it before using
 * this file.
 *
 * The Original Code and all software distributed under the License are
 * distributed on an 'AS IS' basis, WITHOUT WARRANTY OF ANY KIND, EITHER
 * EXPRESS OR IMPLIED, AND APPLE HEREBY DISCLAIMS ALL SUCH WARRANTIES,
 * INCLUDING WITHOUT LIMITATION, ANY WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE OR NON-INFRINGEMENT.  Please see the
 * License for the specific language governing rights and limitations
 * under the License."
 *
 * @APPLE_LICENSE_HEADER_END@
 */
#pragma once

#include "shared/common.h"

#include <fcntl.h>
#include <stdio.h>
#include <sys/_types/_timeval32.h>
#include <utmpx.h>

#define DARWIN_WTMPX "/var/log/wtmpx"
#define DARWIN_UTMPX_VERSION "utmpx-1.00"

struct _utmpx {
    /* Called when the database is used while `fp` is NULL. */
    FILE *(*open)(struct _utmpx *);
    /* Like fcntl on the file of `fp`. */
    int (*lock)(struct _utmpx *, int command, struct flock *);
    struct utmpx ut;
    /* NULL for the database of the container */
    char *utfile;
    FILE *fp;
    bool readonly;
};

struct utmpx32 {
    char ut_user[_UTX_USERSIZE]; /* login name */
    char ut_id[_UTX_IDSIZE];     /* id */
    char ut_line[_UTX_LINESIZE]; /* tty name */
    pid_t ut_pid;                /* process id creating the entry */
    short ut_type;               /* type of this entry */
    struct timeval32 ut_tv;      /* time entry was created */
    char ut_host[_UTX_HOSTSIZE]; /* host name */
    __uint32_t ut_pad[16];       /* reserved for future use */
};

void darwin_setutxent(struct _utmpx *);
void darwin_endutxent(struct _utmpx *);
struct utmpx *darwin_getutxent(struct _utmpx *);
struct utmpx *darwin_getutxid(struct _utmpx *, const struct utmpx *);
struct utmpx *darwin_getutxline(struct _utmpx *, const struct utmpx *);
struct utmpx *darwin_pututxline(struct _utmpx *, const struct utmpx *);
/* Tell the programs that the database of the container has changed. */
void darwin_utmpx_notify(darwin_container *);

const struct utmpx *darwin_utmpx_working_copy(const struct utmpx *, struct utmpx *temp, int onlyid);
void darwin_utmpx_decode(const struct utmpx32 *, struct utmpx *);
void darwin_utmpx_encode(const struct utmpx *, struct utmpx32 *);
