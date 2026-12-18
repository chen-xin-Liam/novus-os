/**
 * Novus OS - one error vocabulary for the service ABI.
 *
 * A refused request used to come back as a bare -1. A caller could tell
 * that something failed but not what failed: a bad pointer, a missing
 * capability and a full budget all looked the same. The service layer now
 * returns one of the codes below, and userland sees the same numbers
 * (mirrored in apps/src/sys.rs).
 *
 * The SVC_ prefix is deliberate. The kernel already has module- and
 * image-format-specific NOVUS_E* families (security/nkm/nkm.h,
 * third_party/nuomi_pl/include/nucfmt.h) with their own values; reusing
 * those names would redefine them. These codes describe the svc ABI only.
 * SVC_OK and SVC_EGENERIC keep the historical 0 / -1 meanings for handlers
 * that still report a generic failure. Every code is negative, so the
 * existing `result < 0` checks in applications stay valid.
 */

#ifndef NOVUS_ERRNO_H
#define NOVUS_ERRNO_H

#define SVC_OK           (0)
#define SVC_EGENERIC     (-1) /* legacy, unspecified failure        */
#define SVC_EINVAL       (-2) /* malformed argument                  */
#define SVC_EFAULT       (-3) /* bad user pointer                    */
#define SVC_EBADF        (-4) /* bad handle / descriptor             */
#define SVC_EACCES       (-5) /* denied by the caller's ABI          */
#define SVC_EPERM        (-6) /* capability missing                  */
#define SVC_ENOMEM       (-7) /* budget or allocation exhausted      */
#define SVC_ENOSPC       (-8) /* no space left on device             */
#define SVC_EBUSY        (-9) /* object still in use                 */
#define SVC_ENOSYS      (-10) /* operation not registered            */
#define SVC_ERANGE      (-11) /* length out of range                 */
#define SVC_EEXIST      (-12) /* object already exists               */
#define SVC_ENOENT      (-13) /* object does not exist               */
#define SVC_EINTR       (-14) /* interrupted before completion       */
#define SVC_EAGAIN      (-15) /* retry later                         */
#define SVC_EFBIG       (-16) /* file too large                      */
#define SVC_ESPIPE      (-17) /* operation not valid on this object  */
#define SVC_ENOTSUP     (-18) /* operation not supported             */
#define SVC_EOVERFLOW   (-19) /* len * size overflow                 */
#define SVC_ETIMEDOUT   (-20) /* deadline expired                    */
#define SVC_ECHILD      (-21) /* the caller has no such child        */
#define SVC_ELOOP       (-22) /* symbolic link loop                  */
#define SVC_ENAMETOOLONG (-23) /* name or path too long              */
#define SVC_ENOTDIR     (-24) /* a directory was required            */
#define SVC_EISDIR      (-25) /* a plain file was required           */
#define SVC_EXDEV       (-26) /* the two are on different volumes    */
#define SVC_ENOTEMPTY   (-27) /* the directory is not empty           */
#define SVC_EREMOTEIO   (-28) /* the device reported an error        */
#define SVC_EIO         (-29) /* a read or write failed              */
#define SVC_ENOEXEC     (-30) /* not a runnable image                */

#define SVC_EMFILE      (-31) /* no descriptor slots available        */
#define SVC_EROFS       (-32) /* read-only volume                     */
#define SVC_ENOTTY      (-33) /* no such ioctl for this object        */

#endif /* NOVUS_ERRNO_H */
