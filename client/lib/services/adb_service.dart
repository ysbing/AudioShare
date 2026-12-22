import 'dart:convert';
import 'dart:io';
import '../models/device_model.dart';

class AdbService {
  String _adbPath = '';
  Process? _launchProcess;

  AdbService() {
    _initAdbPath();
  }

  /// Copies [src] to [dest], writing the bytes directly when Windows refuses
  /// the normal copy because of the source file's EFS encryption.
  ///
  /// A packaged (MSIX) build ships its files with the EFS "encrypted"
  /// attribute. Copying such a file asks Windows to reuse the package's
  /// encryption key for the destination, which fails with
  /// ERROR_ENCRYPTION_FAILED (6000) because that key belongs to the package
  /// identity and not to the signed-in user (issue #9). Writing the bytes
  /// ourselves produces a plain file instead.
  void _copyFile(File src, String dest) {
    try {
      src.copySync(dest);
      return;
    } on FileSystemException catch (e) {
      if (e.osError?.errorCode != 6000) rethrow;
    }
    final bytes = src.readAsBytesSync();
    File(dest).writeAsBytesSync(bytes, flush: true);
  }

  void _initAdbPath() {
    final sep = Platform.pathSeparator;
    final exeDir = File(Platform.resolvedExecutable).parent.path;

    if (Platform.isWindows) {
      // Windows: copy adb.exe + Win32 DLLs to temp so the daemon persists
      // across restarts (the bundle dir may be read-only when installed).
      final tempDir = '${Directory.systemTemp.path}${sep}ysbing${sep}AudioShare${sep}adb';
      final tempAdb = '$tempDir${sep}adb.exe';
      try {
        Directory(tempDir).createSync(recursive: true);
        for (final name in ['adb.exe', 'AdbWinApi.dll', 'AdbWinUsbApi.dll']) {
          final src = File('$exeDir$sep$name');
          if (src.existsSync()) {
            try { _copyFile(src, '$tempDir$sep$name'); } catch (_) {}
          }
        }
        if (File(tempAdb).existsSync()) {
          _adbPath = tempAdb;
          return;
        }
      } catch (_) {}
      _adbPath = '$exeDir${sep}adb.exe';
      return;
    }

    // macOS / Linux: adb is bundled next to the executable by the build phase.
    _adbPath = '$exeDir${sep}adb';
  }

  Future<String> _exec(List<String> arguments) async {
    try {
      final result = await Process.run(_adbPath, arguments);
      final stdout = result.stdout as String;
      final stderr = result.stderr as String;
      if (stdout.isNotEmpty) return stdout;
      if (stderr.isNotEmpty) return stderr;
      return '';
    } catch (_) {
      return '';
    }
  }

  /// Runs adb and throws a [ProcessException] when the process exits non-zero
  /// or fails to launch. Used for operations whose failure must reach the UI
  /// (e.g. pushing the Android server bundle) instead of being silently
  /// swallowed by [_exec].
  Future<void> _execOrThrow(List<String> arguments) async {
    ProcessResult result;
    try {
      result = await Process.run(_adbPath, arguments);
    } on ProcessException catch (e, stackTrace) {
      // Keep the OS error (e.g. "Access is denied") instead of replacing it, so
      // an unrelated launch failure is not always reported as a missing bundle.
      // The hint is appended because a package without the bundled adb is the
      // common cause of a failed push (issue #8).
      const hint = 'Make sure the bundled adb executable is present next to the app.';
      Error.throwWithStackTrace(
        ProcessException(
          _adbPath,
          arguments,
          e.message.isEmpty ? hint : '${e.message} $hint',
          e.errorCode,
        ),
        stackTrace,
      );
    }
    if (result.exitCode != 0) {
      final stderr = (result.stderr as String).trim();
      final stdout = (result.stdout as String).trim();
      final detail = stderr.isNotEmpty ? stderr : stdout;
      throw ProcessException(
        _adbPath,
        arguments,
        detail.isNotEmpty ? detail : 'adb exited with code ${result.exitCode}',
        result.exitCode,
      );
    }
  }

  // Cache device properties: they never change while connected.
  final Map<String, DeviceModel> _deviceCache = {};

  Future<List<DeviceModel>> devices() async {
    var output = await _exec(['devices']);
    if (!output.contains('\tdevice')) {
      await Future.delayed(const Duration(milliseconds: 800));
      output = await _exec(['devices']);
    }
    final lines = LineSplitter().convert(output);
    final devices = <DeviceModel>[];

    for (int i = 1; i < lines.length; i++) {
      final line = lines[i].trim();
      if (line.isEmpty) continue;
      final parts = line.split(RegExp(r'\s+'));
      if (parts.length >= 2 && parts[1] == 'device') {
        final deviceId = parts[0];
        if (_deviceCache.containsKey(deviceId)) {
          devices.add(_deviceCache[deviceId]!);
          continue;
        }
        // Batch all getprop into one shell invocation with labeled output so
        // parsing is order-independent and robust against ADB daemon messages
        // or stray empty lines that would otherwise shift indices.
        final propsOut = await _exec([
          '-s', deviceId, 'shell',
          'echo "sn:\$(getprop ro.serialno)"; '
          'echo "mo:\$(getprop ro.product.model)"; '
          'echo "mf:\$(getprop ro.product.manufacturer)"; '
          'echo "av:\$(getprop ro.build.version.release)"; '
          'echo "al:\$(getprop ro.build.version.sdk)"',
        ]);
        String tag(String t) {
          for (final raw in LineSplitter().convert(propsOut)) {
            final line = raw.trim();
            if (line.startsWith('$t:')) return line.substring(t.length + 1);
          }
          return '';
        }
        final ipPort = _getIpPort(deviceId);
        final model = DeviceModel(
          deviceId: deviceId,
          usb: ipPort.$1.isEmpty || ipPort.$2.isEmpty,
          serialNumber:   tag('sn'),
          model:          tag('mo'),
          manufacturer:   tag('mf'),
          androidVersion: tag('av'),
          apiLevel:       tag('al'),
          ip: ipPort.$1,
          port: ipPort.$2,
        );
        _deviceCache[deviceId] = model;
        devices.add(model);
      }
    }
    // Evict cache entries for devices no longer present.
    _deviceCache.removeWhere((id, _) => !devices.any((d) => d.deviceId == id));
    return devices;
  }

  (String, String) _getIpPort(String deviceId) {
    final regex = RegExp(r'(\d{1,3}\.\d{1,3}\.\d{1,3}\.\d{1,3}):(\d{1,5})');
    final match = regex.firstMatch(deviceId);
    if (match != null) {
      return (match.group(1)!, match.group(2)!);
    }
    return ('', '');
  }

  Future<void> removeAllReverse(String deviceId) async {
    await _exec(['-s', deviceId, 'reverse', '--remove-all']);
  }

  Future<void> reverse(String deviceId, String socketName, String port) async {
    await _exec(['-s', deviceId, 'reverse', 'localabstract:$socketName', 'tcp:$port']);
  }

  Future<void> pushServer(String deviceId) async {
    final exeDir = File(Platform.resolvedExecutable).parent.path;
    // macOS: server APK lives in Contents/Resources/ to avoid codesign failures.
    // Windows: server is placed next to the exe by CMakeLists.txt.
    final serverPath = Platform.isMacOS
        ? '$exeDir/../Resources/server'
        : '$exeDir${Platform.pathSeparator}server';
    final serverFile = File(serverPath);
    if (!serverFile.existsSync()) {
      // Reached when a release archive was packaged without the bundled
      // server asset (e.g. issue #8). Failing fast surfaces the problem
      // instead of letting the connection silently stall on Connecting.
      throw FileSystemException(
        'AudioShare server bundle not found alongside the executable.',
        serverPath,
      );
    }
    // adb runs as a separate process, so it cannot read a file that only exists
    // in a virtual file system (single-file exe built with Enigma Virtual Box,
    // issue #8). Push a real copy from the temp directory, the same way
    // _initAdbPath() handles adb itself.
    final tempDir = '${Directory.systemTemp.path}${Platform.pathSeparator}'
        'ysbing${Platform.pathSeparator}AudioShare';
    Directory(tempDir).createSync(recursive: true);
    final pushPath = '$tempDir${Platform.pathSeparator}server';
    _copyFile(serverFile, pushPath);
    await _execOrThrow(['-s', deviceId, 'push', pushPath, '/data/local/tmp/audioshare']);
  }

  Future<void> launchServer(String deviceId, String socketName) async {
    stopServer();
    // The server of an earlier session is still on the phone when the
    // client was killed instead of stopped. Every one of them keeps the
    // audio output of the phone and a connection of adb, and they make
    // the link to the phone slower and slower. They are killed before
    // the new server starts.
    await _killOldServers(deviceId);
    final serverArgs = <String>[
      '-s', deviceId, 'shell', 'app_process',
      '-Djava.class.path=/data/local/tmp/audioshare',
      '/data/local/tmp',
      'com.ysbing.audioshare.Main',
      'socketName=$socketName',
      'connectCode=$deviceId',
      // The bundle is on the phone. The low latency library of the phone is
      // taken out of it, so the phone needs no app installed.
      'bundlePath=/data/local/tmp/audioshare',
    ];
    _launchProcess = await Process.start(_adbPath, serverArgs);
    _launchProcess!.stdout.transform(utf8.decoder).listen((_) {});
    _launchProcess!.stderr.transform(utf8.decoder).listen((_) {});
  }

  /// Kills the servers that are left on the phone.
  ///
  /// The server stops when its connection is gone. A client that was killed
  /// leaves the adb process it started behind, though, and the connection
  /// of that process stays open. The server of the old session would then
  /// keep the audio output of the phone and a connection of adb, and every
  /// one of them makes the next session slower.
  ///
  /// Every server on the phone is killed, also one that belongs to another
  /// computer: a server that is left behind cannot be told apart from one
  /// that is still wanted.
  Future<void> _killOldServers(String deviceId) async {
    try {
      await Process.run(_adbPath,
          ['-s', deviceId, 'shell', 'pkill', '-f', 'audioshare.Main']);
    } catch (_) {
      // A phone without pkill keeps the old servers. The audio still
      // plays, it is only slower.
    }
  }

  void stopServer() {
    if (_launchProcess != null) {
      _launchProcess!.kill(ProcessSignal.sigkill);
      _launchProcess = null;
    }
  }

  void dispose() {
    stopServer();
    // ADB daemon runs from temp dir and intentionally persists between restarts.
    // No kill-server needed.
  }
}
