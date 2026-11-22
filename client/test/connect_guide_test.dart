import 'dart:async';

import 'package:audioshare/l10n/generated/app_localizations.dart';
import 'package:audioshare/l10n/supported_languages.dart';
import 'package:audioshare/utils/size.dart';
import 'package:audioshare/widgets/connect_guide.dart';
import 'package:flutter/material.dart';
import 'package:flutter_localizations/flutter_localizations.dart';
import 'package:flutter_screenutil/flutter_screenutil.dart' show ScreenUtilInit;
import 'package:flutter_test/flutter_test.dart';

Widget _guide({
  required Future<void> Function() onCheckAgain,
  Locale locale = const Locale('en'),
}) {
  return ScreenUtilInit(
    designSize: designSize,
    child: MaterialApp(
      locale: locale,
      supportedLocales: supportedLocales,
      localizationsDelegates: const [
        AppLocalizations.delegate,
        GlobalMaterialLocalizations.delegate,
        GlobalWidgetsLocalizations.delegate,
        GlobalCupertinoLocalizations.delegate,
      ],
      home: Scaffold(body: ConnectGuide(onCheckAgain: onCheckAgain)),
    ),
  );
}

void main() {
  // The guide keeps a halo animating while no device is connected, so the
  // tests below pump single frames instead of settling.
  testWidgets('lists the steps that lead to USB debugging', (tester) async {
    await tester.pumpWidget(_guide(onCheckAgain: () async {}));
    await tester.pump();

    expect(find.text('No devices found'), findsOneWidget);
    expect(find.text('Open Developer options'), findsOneWidget);
    expect(find.text('Turn on USB debugging'), findsOneWidget);
    expect(find.text('Connect and allow'), findsOneWidget);
    expect(find.text('Check again'), findsOneWidget);
  });

  testWidgets('is shown in the language of the app', (tester) async {
    await tester.pumpWidget(_guide(
      onCheckAgain: () async {},
      locale: const Locale('zh'),
    ));
    await tester.pump();

    expect(find.text('未找到设备'), findsOneWidget);
    expect(find.text('打开开发者选项'), findsOneWidget);
    expect(find.text('重新检测'), findsOneWidget);
  });

  testWidgets('polls for devices when the button is pressed', (tester) async {
    var calls = 0;
    await tester.pumpWidget(_guide(onCheckAgain: () async {
      calls++;
    }));
    await tester.pump();

    await tester.tap(find.text('Check again'));
    await tester.pump();

    expect(calls, 1);
  });

  testWidgets('waits for the poll before offering the button again',
      (tester) async {
    final completer = Completer<void>();
    await tester.pumpWidget(_guide(onCheckAgain: () => completer.future));
    await tester.pump();

    await tester.tap(find.text('Check again'));
    await tester.pump();
    expect(find.byType(CircularProgressIndicator), findsOneWidget);

    completer.complete();
    await tester.pump();
    expect(find.byType(CircularProgressIndicator), findsNothing);
    expect(find.text('Check again'), findsOneWidget);
  });
}
