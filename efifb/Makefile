# `kconfig.mk` defines variables used to conditionally add files to $(SRCS).
.include "../kconfig.mk"

SRCDIR=	${.CURDIR}

KMOD=	efifb_drm

EXPORT_SYMS=	YES

.PATH:	${SRCDIR} ${.CURDIR:H}/drivers/gpu/drm

SRCS= efifb_drm.c

SRCS+=	\
	opt_drm.h		\
	opt_platform.h		\
	opt_syscons.h		\
	opt_teken.h		\
	opt_splash.h		\
	vnode_if.h		\
	bus_if.h		\
	device_if.h		\
	pci_if.h		\
	fb_if.h

CLEANFILES+= ${KMOD}.ko.full ${KMOD}.ko.debug

SRCS+= opt_linuxkpi.h
.include <bsd.kmod.mk>
CFLAGS+= -include ${SYSDIR}/compat/linuxkpi/common/include/linux/kconfig.h

# These Makefiles are included after <bsd.kmod.mk> because they expand
# variables defined by it.
.include "../linuxkpi_version.mk"
.include "../compiler_flags.mk"

CFLAGS+= -I${.CURDIR:H}/linuxkpi/gplv2/include
CFLAGS+= -I${.CURDIR:H}/linuxkpi/bsd/include
CFLAGS+= -I${SYSDIR}/compat/linuxkpi/common/include
CFLAGS+= -I${SYSDIR}/compat/linuxkpi/dummy/include

CFLAGS+= -I${.CURDIR:H}/include
CFLAGS+= -I${.CURDIR:H}/include/uapi
CFLAGS+= -I${.CURDIR:H}/drivers/gpu
CFLAGS+= -I${SRCDIR}


CFLAGS+= '-DKBUILD_MODNAME="efifb_drm"'
CFLAGS+= '-DLINUXKPI_PARAM_PREFIX=efifb_drm_' -DDRM_SYSCTL_PARAM_PREFIX=_efifb_drm

# The full shared KCONFIG set, as every kmod in this tree uses: DRM
# header struct layouts and inline functions depend on CONFIG_* values,
# so all modules must see the same set as drm.ko or their ABIs diverge.
CFLAGS+= ${KCONFIG:C/(.*)/-DCONFIG_\1/}

CWARNFLAGS+= -Wno-gnu-pointer-arith
