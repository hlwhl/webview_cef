import 'package:flutter/gestures.dart';
import 'package:flutter/services.dart';
import 'package:flutter/widgets.dart';
import 'package:flutter_test/flutter_test.dart';
import 'package:webview_cef/webview_cef.dart';

const int _browserId = 7;

void main() {
  TestWidgetsFlutterBinding.ensureInitialized();

  const MethodChannel channel = MethodChannel('webview_cef');
  final List<MethodCall> calls = <MethodCall>[];

  setUp(() {
    calls.clear();
    TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger
        .setMockMethodCallHandler(channel, (MethodCall call) async {
      calls.add(call);
      return call.method == 'create' ? <int>[_browserId, 1] : null;
    });
  });

  tearDown(() {
    TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger
        .setMockMethodCallHandler(channel, null);
  });

  Future<void> pumpWebView(WidgetTester tester) async {
    late final WebViewController controller;
    await tester.runAsync(() async {
      await WebviewManager().initialize();
      controller = WebviewManager().createWebView();
      await controller.initialize('about:blank');
    });
    await tester.pumpWidget(Directionality(
      textDirection: TextDirection.ltr,
      child: controller.webviewWidget,
    ));
    await tester.pump(const Duration(milliseconds: 100));
    calls.clear();
  }

  List<dynamic> touchArgs() => calls
      .where((MethodCall call) => call.method == 'sendTouchEvent')
      .map((MethodCall call) => call.arguments)
      .toList();

  testWidgets('touch is sent as down, move and up for the same contact',
      (WidgetTester tester) async {
    await pumpWebView(tester);

    final TestGesture gesture = await tester.startGesture(
        const Offset(10.5, 20.25),
        kind: PointerDeviceKind.touch,
        pointer: 3);
    await gesture.moveTo(const Offset(12.75, 22.5));
    await gesture.up();
    await tester.pump(const Duration(milliseconds: 100));

    expect(touchArgs(), <List<Object>>[
      <Object>[_browserId, 0, 3, 10.5, 20.25, 0.0, 0.0],
      <Object>[_browserId, 2, 3, 12.75, 22.5, 0.0, 0.0],
      <Object>[_browserId, 1, 3, 12.75, 22.5, 0.0, 0.0],
    ]);
    expect(calls.map((MethodCall call) => call.method),
        isNot(contains(startsWith('cursorClick'))));
  });

  testWidgets('a cancelled touch is sent as a cancel',
      (WidgetTester tester) async {
    await pumpWebView(tester);

    final TestGesture gesture = await tester.startGesture(const Offset(5, 5),
        kind: PointerDeviceKind.touch, pointer: 4);
    await gesture.cancel();
    await tester.pump(const Duration(milliseconds: 100));

    expect(touchArgs().map((dynamic args) => (args as List<dynamic>)[1]),
        <int>[0, 3]);
  });

  testWidgets('each finger keeps its own id', (WidgetTester tester) async {
    await pumpWebView(tester);

    final TestGesture first = await tester.startGesture(const Offset(1, 1),
        kind: PointerDeviceKind.touch, pointer: 5);
    final TestGesture second = await tester.startGesture(const Offset(2, 2),
        kind: PointerDeviceKind.touch, pointer: 6);
    await first.up();
    await second.up();
    await tester.pump(const Duration(milliseconds: 100));

    expect(
        touchArgs().map(
            (dynamic args) => <dynamic>[(args as List<dynamic>)[1], args[2]]),
        <List<int>>[
          <int>[0, 5],
          <int>[0, 6],
          <int>[1, 5],
          <int>[1, 6],
        ]);
  });

  testWidgets('touch radii are forwarded', (WidgetTester tester) async {
    await pumpWebView(tester);

    tester.binding.handlePointerEvent(const PointerDownEvent(
        pointer: 8,
        kind: PointerDeviceKind.touch,
        position: Offset(3, 4),
        radiusMajor: 6,
        radiusMinor: 2.5));
    tester.binding.handlePointerEvent(const PointerUpEvent(
        pointer: 8, kind: PointerDeviceKind.touch, position: Offset(3, 4)));
    await tester.pump(const Duration(milliseconds: 100));

    expect(touchArgs().first, <Object>[_browserId, 0, 8, 3.0, 4.0, 6.0, 2.5]);
  });

  testWidgets('mouse input keeps the cursor path', (WidgetTester tester) async {
    await pumpWebView(tester);

    final TestGesture gesture = await tester.startGesture(const Offset(10, 20),
        kind: PointerDeviceKind.mouse);
    await gesture.up();
    await tester.pump(const Duration(milliseconds: 100));

    expect(touchArgs(), isEmpty);
    expect(calls.map((MethodCall call) => call.method),
        containsAllInOrder(<String>['cursorClickDown', 'cursorClickUp']));
  });
}
