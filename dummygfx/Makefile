# `kconfig.mk` defines variables used to conditionally add files to $(SRCS).
.include "../kconfig.mk"

SRCDIR=	${.CURDIR}

.PATH:	${SRCDIR}

KMOD=	dummygfx

EXPORT_SYMS=	YES

SRCS=	\
	dummygfx_drv.c \
	dummygfx_debugfs.c

SRCS	+=			\
	opt_acpi.h		\
	opt_drm.h		\
	opt_platform.h		\
	opt_splash.h		\
	opt_syscons.h		\
	opt_teken.h		\
	acpi_if.h		\
	bus_if.h		\
	fb_if.h			\
	device_if.h		\
	pci_if.h		\
	vnode_if.h

CLEANFILES+= ${KMOD}.ko.full ${KMOD}.ko.debug

# LinuxKPI headers require the generated options and common configuration.
SRCS+=	opt_linuxkpi.h

.include <bsd.kmod.mk>

CFLAGS+= -include ${SYSDIR}/compat/linuxkpi/common/include/linux/kconfig.h

# These Makefiles are included after <bsd.kmod.mk> because they expand
# variables defined by it.
.include "../linuxkpi_version.mk"
.include "../compiler_flags.mk"

CFLAGS+= -I${.CURDIR:H}/linuxkpi/gplv2/include
CFLAGS+= -I${SYSDIR}/compat/linuxkpi/common/include

CFLAGS+= -I${.CURDIR:H}/include
CFLAGS+= -I${.CURDIR:H}/include/drm
CFLAGS+= -I${.CURDIR:H}/include/uapi
CFLAGS+= -I${SRCDIR:H}/drivers/gpu

CFLAGS+= '-DKBUILD_MODNAME="${KMOD}"'
CFLAGS+= '-DLINUXKPI_PARAM_PREFIX=dummygfx_'
CFLAGS+= -include ${SRCDIR:H}/drivers/gpu/drm/drm_os_config.h

CWARNFLAGS += -Wno-cast-qual
