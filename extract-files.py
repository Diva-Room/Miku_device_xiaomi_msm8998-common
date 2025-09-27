#!/usr/bin/env -S PYTHONPATH=../../../tools/extract-utils python3
#
# SPDX-FileCopyrightText: 2024 The LineageOS Project
# SPDX-License-Identifier: Apache-2.0
#

import os
from functools import partial

import extract_utils.tools

extract_utils.tools.DEFAULT_PATCHELF_VERSION = '0_17_2'

from extract_utils.main import (
    ExtractUtils,
    ExtractUtilsModule,
)
from extract_utils.fixups_blob import (
    blob_fixup,
    blob_fixups_user_type,
)
from extract_utils.fixups_lib import (
    lib_fixup_remove,
    lib_fixups,
    lib_fixups_user_type,
)
from extract_utils.tools import patchelf_version_path_map
from extract_utils.utils import run_cmd

namespace_imports = [
    'device/xiaomi/msm8998-common',
    'hardware/qcom-caf/common/libqti-perfd-client',
    'hardware/qcom-caf/sdm660',
    'hardware/qcom-caf/wlan',
    'vendor/qcom/opensource/commonsys/display',
    'vendor/qcom/opensource/commonsys-intf/display',
    'vendor/qcom/opensource/dataservices',
    'vendor/qcom/opensource/display',
]


def lib_fixup_proto_lite(lib: str, partition: str, *args, **kwargs):
    return 'libprotobuf-cpp-lite' if partition == 'vendor' else lib


def lib_fixup_vendor_suffix(lib: str, partition: str, *args, **kwargs):
    return f'{lib}_{partition}' if partition == 'vendor' else None


lib_fixups: lib_fixups_user_type = {
    **lib_fixups,
    (
        'com.qualcomm.qti.dpm.api@1.0',
        'dirac_resource.so',
        'vendor.qti.hardware.data.connection@1.0',
        'vendor.qti.hardware.data.connection@1.1',
        'vendor.qti.diaghal-V1-ndk',
        'vendor.qti.hardware.dpmaidlservice-V1-ndk',
    ): lib_fixup_vendor_suffix,
    (
        'libprotobuf-cpp-lite-6.33.5',
        'libprotobuf-cpp-lite-6.33.5-absl20260526',
    ): lib_fixup_proto_lite,
    (
        'android.hardware.radio.c_shim@1.0',
        'android.hardware.radio.c_shim@1.1',
        'android.hardware.radio.c_shim@1.2',
    ): lib_fixup_remove,
}

_ion_legacy_symbol_map = {
    'open': 'ion_legacy_open',
    '__open_2': 'ion_legacy_open_2',
    'ioctl': 'ion_legacy_ioctl',
}


def _rename_ion_legacy_symbols(
    syms: tuple[str, ...],
    ctx,
    file,
    file_path: str,
    tmp_dir: str | None = None,
    *args,
    **kwargs,
):
    map_path = os.path.join(tmp_dir, 'ion_legacy_syms.txt')
    with open(map_path, 'w') as f:
        for sym in syms:
            f.write(f'{sym} {_ion_legacy_symbol_map[sym]}\n')
    run_cmd(
        [
            patchelf_version_path_map['0_18'],
            '--rename-dynamic-symbols',
            map_path,
            file_path,
        ]
    )


def _ion_legacy_blob_fixup(
    syms: tuple[str, ...],
    fixup: blob_fixup | None = None,
    add_needed: bool = True,
    clear_ver: bool = True,
) -> blob_fixup:
    if fixup is None:
        fixup = blob_fixup()
    if clear_ver:
        for sym in syms:
            fixup.clear_symbol_version(sym)
    if add_needed:
        fixup.add_needed('libion_dmaheap.so')
    return fixup.call(partial(_rename_ion_legacy_symbols, syms))


def _strip_diag_coresight(ctx, file, file_path: str, *args, **kwargs):
    with open(file_path, 'r') as f:
        data = f.read()
    idx = data.find('\non boot\n')
    if idx != -1:
        data = data[:idx] + '\n'
    with open(file_path, 'w') as f:
        f.write(data)


def _sanitize_izat_groups(ctx, file, file_path: str, *args, **kwargs):
    invalid = {'qwes', 'vendor_ssgtzd', 'leprop', 'can', 'plugdev', 'vnw', 'powermgr', 'locclient'}
    out = []
    with open(file_path, 'r') as f:
        for ln in f:
            if ln.startswith('PROCESS_GROUPS='):
                grps = [g for g in ln.strip().split('=', 1)[1].split() if g not in invalid]
                out.append('PROCESS_GROUPS=' + ' '.join(grps) + '\n')
            else:
                out.append(ln)
    with open(file_path, 'w') as f:
        f.writelines(out)


blob_fixups: blob_fixups_user_type = {
    'vendor/lib/hw/camera.msm8998.so': _ion_legacy_blob_fixup(
        ('ioctl',),
        blob_fixup()
        .binary_regex_replace(b'service.bootanim.exit', b'service.bootanim.zzzz')
        .binary_regex_replace(b'\xc1\x68\xd0\xe9\x0d\x20\xcd\xe9\x03\x20', b'\xc1\x68\xd0\xe9\x12\x20\xcd\xe9\x03\x20')
        .binary_regex_replace(b'\xdb\xf8\x00\x10\x08\x9a\x49\x6b\xc6\xe9\x04\x21', b'\xdb\xf8\x00\x10\x08\x9a\x89\x6c\xc6\xe9\x04\x21')
        .remove_needed('android.hidl.base@1.0.so')
        .remove_needed('libminikin.so')
        .replace_needed('android.frameworks.displayservice@1.0.so', 'lineage.frameworks.displayservice@1.0.so'),
    ),
    (
        'vendor/lib/lib_lowlight.so',
        'vendor/lib/libSonyIMX386PdafLibrary.so',
        'vendor/lib/libXMFD_AgeGender.so',
        'vendor/lib/libarcsoft_beautyshot.so',
        'vendor/lib/libarcsoft_beautyshot_image_algorithm.so',
        'vendor/lib/libarcsoft_beautyshot_video_algorithm.so',
        'vendor/lib/libarcsoft_dualcam_optical_zoom.so',
        'vendor/lib/libarcsoft_dualcam_optical_zoom_control.so',
        'vendor/lib/libarcsoft_dualcam_refocus.so',
        'vendor/lib/libmorpho_easy_hdr.so',
        'vendor/lib/libmorpho_hdr_checker.so',
    ): blob_fixup()
        .replace_needed('libstdc++.so', 'libstdc++_vendor.so'),
    'vendor/lib/lib_lowlight_dxo.so': blob_fixup()
        .fix_soname()
        .replace_needed('libstdc++.so', 'libstdc++_vendor.so'),
    'vendor/lib/libFaceGrade.so': blob_fixup()
        .remove_needed('libandroid.so')
        .replace_needed('libstdc++.so', 'libstdc++_vendor.so'),
    'vendor/lib/libMiCameraHal.so': blob_fixup()
        .add_needed('libcamera_shim.so')
        .add_needed('libpiex_shim.so')
        .clear_symbol_version('AHardwareBuffer_acquire')
        .clear_symbol_version('AHardwareBuffer_describe')
        .clear_symbol_version('AHardwareBuffer_release')
        .remove_needed('libft2.so')
        .remove_needed('libharfbuzz_ng.so')
        .remove_needed('libheif.so')
        .remove_needed('libicuuc.so')
        .remove_needed('libminikin.so')
        .replace_needed('libdng_sdk.so', 'libdng_sdk_shim.so'),
    'vendor/lib/libarcsoft_beauty_shot.so': blob_fixup()
        .remove_needed('libandroid.so')
        .replace_needed('libstdc++.so', 'libstdc++_vendor.so'),
    'vendor/lib/libmmcamera_faceproc.so': blob_fixup()
        .clear_symbol_version('__aeabi_memcpy')
        .clear_symbol_version('__aeabi_memset')
        .clear_symbol_version('__gnu_Unwind_Find_exidx'),
    'vendor/lib/libmmcamera_hdr_gb_lib.so': blob_fixup()
        .add_needed('liblog.so')
        .replace_needed('libstdc++.so', 'libstdc++_vendor.so'),
    (
        'vendor/lib/libmmcamera_pdaf.so',
        'vendor/lib/libmmcamera_pdafcamif.so',
        'vendor/lib/libmmcamera_tintless_bg_pca_algo.so',
    ): blob_fixup()
        .add_needed('liblog.so'),
    'vendor/lib/libmmcamera2_sensor_modules.so': blob_fixup()
        .binary_regex_replace(b'/data/misc/camera/camera_lsc_caldata.txt', b'/data/vendor/camera/camera_lsc_calib.txt'),
    'vendor/lib/libmmcamera2_stats_modules.so': blob_fixup()
        .remove_needed('libandroid.so')
        .remove_needed('libgui.so'),
    'vendor/lib/libmpbase.so': blob_fixup()
        .remove_needed('libandroid.so')
        .replace_needed('libstdc++.so', 'libstdc++_vendor.so'),
    'vendor/lib64/libdlbdsservice.so': blob_fixup()
        .replace_needed('libstagefright_foundation.so', 'libstagefright_foundation-v33.so'),
    'vendor/lib64/libril-qc-hal-qmi.so': blob_fixup()
        .replace_needed('android.hardware.radio.config@1.0.so', 'android.hardware.radio.c_shim@1.0.so')
        .replace_needed('android.hardware.radio.config@1.1.so', 'android.hardware.radio.c_shim@1.1.so')
        .replace_needed('android.hardware.radio.config@1.2.so', 'android.hardware.radio.c_shim@1.2.so'),
    'vendor/lib64/hw/vendor.qti.hardware.soter-impl.so': blob_fixup()
        .remove_needed('libhwbinder.so'),
    'system_ext/app/QtiTelephonyService/QtiTelephonyService.apk': blob_fixup()
        .apktool_patch('blob-patches/QtiTelephonyService'),
    'system_ext/priv-app/ims/ims.apk': blob_fixup()
        .apktool_patch('blob-patches/ims'),
    'system_ext/priv-app/qcrilmsgtunnel/qcrilmsgtunnel.apk': blob_fixup()
        .apktool_patch('blob-patches/qcrilmsgtunnel'),
    (
        'vendor/lib/libQSEEComAPI.so',
        'vendor/lib64/libQSEEComAPI.so',
        'vendor/lib/libacdbloader.so',
        'vendor/lib/libfastcvopt.so',
        'vendor/lib64/lib-imsvtcore.so',
    ): blob_fixup()
        .replace_needed('libion.so', 'libion_dmaheap.so'),
    ('vendor/lib/libgsl.so', 'vendor/lib64/libgsl.so'): _ion_legacy_blob_fixup(
        ('open', '__open_2', 'ioctl'),
        blob_fixup().replace_needed('libion.so', 'libion_dmaheap.so'),
        add_needed=False,
    ),
    (
        'vendor/lib/libgpustats.so',
        'vendor/lib64/libgpustats.so',
        'vendor/lib64/hw/sensors.msm8998.so',
        'vendor/lib/libvpplibrary.so',
        'vendor/lib/libjpegdmahw.so',
        'vendor/lib/libjpegehw.so',
        'vendor/lib/libmmjpeg.so',
    ): _ion_legacy_blob_fixup(('__open_2', 'ioctl')),
    (
        'vendor/lib/libmmcamera2_iface_modules.so',
        'vendor/lib/libmmcamera2_imglib_modules.so',
        'vendor/lib/libmmcamera2_pp_buf_mgr.so',
        'vendor/lib/libmmjpeg_interface.so',
    ): _ion_legacy_blob_fixup(('__open_2', 'ioctl'), clear_ver=False),
    (
        'vendor/lib/libmmqjpeg_codec.so',
        'vendor/lib/libmmqjpegdma.so',
    ): _ion_legacy_blob_fixup(('open', '__open_2', 'ioctl')),
    (
        'vendor/lib/libmm-qcamera.so',
        'vendor/lib/libmmcamera_imglib.so',
    ): _ion_legacy_blob_fixup(('open', '__open_2', 'ioctl'), clear_ver=False),
    'vendor/lib/libhal_dbg.so': _ion_legacy_blob_fixup(('open', '__open_2')),
    'vendor/lib/libmmcamera_dbg.so': _ion_legacy_blob_fixup(('open',), clear_ver=False),
    'vendor/bin/netmgrd': blob_fixup()
        .binary_regex_replace(
            b'\x68\x02\x40\x39\x1f\xd1\x00\x71\x00\x0c\x00\x54\x1f\xd5\x00\x71\x41\x18\x00\x54',
            b'\x68\x02\x40\x39\x1f\xd1\x00\x71\x00\x0c\x00\x54\x1f\xd5\x00\x71\x43\x18\x00\x54',
        )
        .binary_regex_replace(
            b'\x68\x02\x40\x39\x1f\xd1\x00\x71\xc0\x17\x00\x54\x1f\xd5\x00\x71\x81\x23\x00\x54',
            b'\x68\x02\x40\x39\x1f\xd1\x00\x71\xc0\x17\x00\x54\x1f\xd5\x00\x71\x83\x23\x00\x54',
        ),
    'vendor/lib64/libqmiservices-v37.so': blob_fixup()
        .fix_soname(),
    (
        'vendor/bin/adpl',
        'vendor/bin/cnd',
        'vendor/bin/vendor.dpmd',
        'vendor/lib64/libcne.so',
        'vendor/lib64/libwms.so',
        'vendor/lib64/vendor.libdpmframework.so',
    ): blob_fixup()
        .replace_needed('libqmiservices.so', 'libqmiservices-v37.so'),
    (
        'vendor/lib64/libqmi.so',
        'vendor/lib64/libqmi_client_helper.so',
        'vendor/lib64/libqmi_client_qmux.so',
        'vendor/lib64/libqmi_legacy.so',
    ): blob_fixup()
        .remove_needed('libqmiservices.so'),
    ('vendor/lib64/libwqe.so', 'vendor/bin/lowi-server'): blob_fixup()
        .replace_needed(
            'libprotobuf-cpp-lite-6.33.5.so',
            'libprotobuf-cpp-lite-6.33.5-absl20260526.so',
        ),
    'vendor/etc/init/cnd.rc': blob_fixup()
        .regex_replace(' oem_2912', ''),
    'vendor/etc/init/vendor.qti.diag.rc': blob_fixup()
        .call(_strip_diag_coresight),
    (
        'vendor/etc/init/android.hardware.gnss-aidl-service-qti.rc',
        'vendor/etc/init/xtwifi-client.rc',
    ): blob_fixup()
        .regex_replace(' vendor_ssgtzd', ''),
    'vendor/etc/izat_process.conf': blob_fixup()
        .call(_sanitize_izat_groups),
    'system_ext/lib64/lib-imsvideocodec.so': blob_fixup()
        .add_needed('libgui_shim.so'),
    'vendor/lib64/hw/keystore.msm8998.so': blob_fixup()
        .replace_needed('libcrypto.so', 'libcrypto-v33.so'),
}  # fmt: skip

module = ExtractUtilsModule(
    'msm8998-common',
    'xiaomi',
    blob_fixups=blob_fixups,
    lib_fixups=lib_fixups,
    namespace_imports=namespace_imports,
)

if __name__ == '__main__':
    utils = ExtractUtils.device(module)
    utils.run()
