/// A message that was sent by JavaScript code running in a [WebView].
class JavascriptMessage {
  /// Constructs a JavaScript message object.
  ///
  /// The `message` parameter must not be null.
  const JavascriptMessage(this.message, this.callbackId, this.frameId,
      {this.frameUrl = '', this.isMainFrame = true});

  /// The contents of the message that was sent by the JavaScript code.
  final String message;

  //  The callbackId of the JavaScript code
  final String callbackId;
  //  the frameId of the webview frame
  final String frameId;

  /// The URL of the frame that sent the message.
  ///
  /// Any frame can send messages, including cross-origin iframes and whatever
  /// site the view has navigated to, so a handler that does anything
  /// privileged should check this against the origins it trusts.
  final String frameUrl;

  /// Whether the message came from the main frame rather than an iframe.
  final bool isMainFrame;
}

final RegExp _validChannelNames = RegExp(
    r'^[A-Za-z_$][A-Za-z0-9_$]*(\.[A-Za-z_$][A-Za-z0-9_$]*)*$');

/// A named channel for receiving messaged from JavaScript code running inside a web view.
class JavascriptChannel {
  /// Constructs a Javascript channel.
  ///
  /// The parameters `name` and `onMessageReceived` must not be null.
  JavascriptChannel({
    required this.name,
    required this.onMessageReceived,
  }) : assert(_validChannelNames.hasMatch(name));

  /// The channel's name.
  ///
  /// Passing this channel object as part of a [WebView.javascriptChannels] adds a channel object to
  /// the Javascript window object's property named `name`.
  ///
  /// The name must be a JavaScript identifier, optionally dotted (such as `App.bridge`).
  /// The native side applies the same rule. Missing parent objects of a dotted name are created.
  ///
  /// An existing `window` property with this name is replaced only if it holds a function.
  ///
  /// See also [WebView.javascriptChannels] for more details on the channel registration mechanism.
  final String name;

  /// A callback that's invoked when a message is received through the channel.
  final JavascriptMessageHandler onMessageReceived;
}

/// Callback type for handling messages sent from Javascript running in a web view.
typedef JavascriptMessageHandler = void Function(JavascriptMessage message);
