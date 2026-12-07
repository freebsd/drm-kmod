# AMD ISP 4.1 camera driver (video(4), no LinuxKPI).

SRCDIR=	${.CURDIR:H:H}/drivers/gpu/drm/amd/amdgpu

KMOD=	amdisp
SRCS=	amdisp.c
SRCS+=	acpi_if.h bus_if.h device_if.h gpio_if.h opt_acpi.h video_if.h
CFLAGS+= -I${SRCDIR}

.include <bsd.kmod.mk>
