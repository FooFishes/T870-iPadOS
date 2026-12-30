"""生成 AVCaptureSession.plist：CMCapture 据此告诉应用有哪些相机、每个相机有哪些格式。

系统自带的那份（CMCapture.framework/J120）按苹果的传感器列出十几种格式，我们的镜头只有一种画面（Stream.h 的 NATIVE_WIDTH × NATIVE_HEIGHT），
其余大小都从它裁剪、缩放得到。键名取自系统自带的文件。
"""
import plistlib

WIDTH, HEIGHT, RATE = 1920, 1440, 30      # 与 Stream.h 相同，build.py 会核对
SIZES = {'1080p30': (1920, 1080), '720p30': (1280, 720), '540p30': (960, 540), '1920x1440': (1920, 1440), '1024x768': (1024, 768),
         '640x480': (640, 480), '480x360': (480, 360), '352x288': (352, 288), '192x144': (192, 144)}
PRESETS = {'High': '1080p30', '1920x1080': '1080p30', '1280x720': '720p30', '640x480': '640x480', 'Medium': '480x360', '352x288': '352x288',
           'Low': '192x144', 'Photo': '1920x1440'}
SMALL = {'High': '720p30', '1920x1080': '720p30'}      # 录像先用 720p30 时的替换，见 Encoder.c


def camera(name, sizes):
    # 不能写 CaptureStillsFromVideoStream：那样照片从视频输出里取，应用只有预览和拍照时，CMCapture 会因为视频输出没有格式而抛出异常
    formats = {key: {'Width': w, 'Height': h, 'CaptureStreamFormat': 'Main'} for key, (w, h) in SIZES.items()}
    formats['Common'] = {'AEMaxGain': 16, 'TemporalNoiseReductionMode': 0}
    presets = {f'AVCaptureSessionPreset{key}': {'DeviceFormat': value, 'MinFrameRate': 15, 'MaxFrameRate': RATE} for key, value in {**PRESETS, **sizes}.items()}
    presets['Common'] = {'VideoCodec': 'avc1', 'MinFrameRate': 15, 'MaxFrameRate': RATE, 'VideoCompressionProperties': {'MaxKeyFrameIntervalDuration': 1}}
    return {'mediaType': 'vide', 'uniqueName': name, 'minimumFocusDistance': -1, 'hasFlash': False, 'hasTorch': False,
            'MultiStream': {'AVCaptureDeviceFormats': formats, 'AVCaptureSessionPresets': presets,
                            'FigCaptureStreamFormats': {'Main': {'SensorWidth': WIDTH, 'SensorHeight': HEIGHT}}}}


def microphone():
    """与系统自带的内容相同的几项，录像时要用。"""
    low = {'RequiredNumChannels': 1, 'RequiredSampleRate': 22050, 'RequiredBitRatePerChannel': 24000}
    names = ['High', 'High60', 'Medium', 'Low', 'Photo', '352x288', '640x480', '1280x720', '1920x1080', '3840x2160', 'InputPriority']
    device = {f'AVCaptureSessionPreset{name}': low if name in ('Low', '352x288') else {} for name in names}
    device['AVCaptureSessionPresetCommon'] = {'PreferredSampleRate': 44100, 'BitRatePerChannelForPreferredSampleRate': 96000}
    return {'mediaType': 'soun', 'uniqueName': 'Microphone', 'prefersDecoupledIO': True, **device}


def profile(sizes={}):
    limits = {'MaxWidth': 4096, 'MaxHeight': 4096}
    return plistlib.dumps({'AVCaptureDevices': [camera('Back Camera', sizes), camera('Front Camera', sizes), microphone()],
                           'AVCaptureDeviceCommonSettings': {'wideColorSupported': False},
                           'AVH264Settings': {'Photo': limits, 'Video': limits}})
