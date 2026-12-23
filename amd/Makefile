# $FreeBSD$

AMDGPU_ARCH=	amd64 \
		aarch64 \
		powerpc64 \
		powerpc64le \
		riscv64 \
		riscv64sf

.if !empty(AMDGPU_ARCH:M${MACHINE_ARCH})
_amdgpu=	amdgpu
.endif

.if ${MACHINE_CPUARCH} == "amd64"
# _amdkfd=	amdkfd
.endif

# The camera driver needs video(4) (FreeBSD 16).
.if ${MACHINE_CPUARCH} == "amd64" && \
    exists(${SYSDIR:U/usr/src/sys}/dev/video/video_if.m)
_amdisp=	amdisp
.endif

SUBDIR=	${_amdgpu} \
	${_amdkfd} \
	${_amdisp}

.include <bsd.subdir.mk>
