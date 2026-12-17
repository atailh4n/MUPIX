/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_SERVICE_H
#define KERNEL_SERVICE_H

#include <stdint.h>

/**
 * Service namespace (/services).
 *
 * Servers are discovered by NAME instead of by inherited fixed descriptors.
 * A server publishes the endpoint descriptor it already owns with
 * service_publish(); a client resolves the name with service_open() and gets
 * its own descriptor for the same object.  /devices works the same way for
 * hardware windows (device_open, syscall 81).
 *
 * The namespace is rooted at /services, a root-owned directory created at
 * boot by service_init().  Like /devices it is created with mode 0, meaning
 * "nothing for non-owners"; today directory mode is not enforced while
 * walking a path (the final object's owner/mode decides access), so the
 * practical access model is:
 *
 *   - publishing and unpublishing are root-only (uid 0) for now;
 *   - opening a service applies the service object's own security: an
 *     endpoint is owned by the uid that created it with mode ALL, so every
 *     client can open it.  Per-service modes (e.g. a console endpoint only
 *     writable by a session) are future work.
 *
 * A published name is a WEAK reference: it does not keep the object alive.
 * When the server closes its last handle (or exits), the object is destroyed
 * and the name disappears with it, so a stale service is never reachable.
 */

/* Longest service name, in bytes (the directory holds short names only). */
#define SERVICE_NAME_MAX 63

/* Name of the directory below the object root. */
#define SERVICE_DIRECTORY_NAME "services"

/**
 * service_init - Create /services below the object root
 *
 * Called once from kernel_main() after object_init().  Returns 0 or a
 * negative errno (-ENOMEM when the directory or its name entry cannot be
 * allocated).
 */
int service_init(void);

/**
 * service_publish - Name @fd's object below /services as @name
 * @fd:   descriptor of the object to publish (any access mask)
 * @name: kernel string, 1..SERVICE_NAME_MAX bytes, no '/'
 *
 * Root only (-EACCES otherwise).  Publishing the SAME object under the same
 * name again is a no-op returning 0; a different object already using the
 * name is -EEXIST.  Returns 0 or a negative errno (-EBADF, -EINVAL,
 * -ENAMETOOLONG, -EEXIST, -ENODEV before service_init).
 */
int service_publish(int fd, const char *name);

/**
 * service_unpublish - Remove @name from /services
 *
 * Root only.  The object itself keeps living through its handles; only the
 * name goes away.  Returns 0, -ENOENT (no such name) or another negative
 * errno.
 */
int service_unpublish(const char *name);

/**
 * service_open - Resolve /services/@name and install a descriptor
 * @name:   kernel string, 1..SERVICE_NAME_MAX bytes, no '/'
 * @access: requested OBJECT_ACCESS_* mask
 *
 * The client entry point.  Access is decided once, from the service
 * object's owner/mode (root gets OBJECT_ACCESS_ALL).  Returns a new fd or a
 * negative errno (-ENOENT for an unknown service, -EACCES, -EMFILE, ...).
 */
int service_open(const char *name, uint32_t access);

#endif /* KERNEL_SERVICE_H */
