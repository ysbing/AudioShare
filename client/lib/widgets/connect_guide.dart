import 'dart:math' as math;

import 'package:flutter/material.dart';

import '../l10n/generated/app_localizations.dart';
import '../utils/size.dart';

/// The empty state shown while AudioShare has not found a device yet.
///
/// It doubles as the onboarding: a phone only turns up over ADB once USB
/// debugging is on, so the steps that get the user there sit right next to
/// the empty list instead of in a separate manual.
class ConnectGuide extends StatefulWidget {
  const ConnectGuide({super.key, required this.onCheckAgain});

  /// Polls for devices right away, so the guide disappears as soon as the
  /// phone turns up instead of waiting for the next scheduled poll.
  final Future<void> Function() onCheckAgain;

  @override
  State<ConnectGuide> createState() => _ConnectGuideState();
}

class _ConnectGuideState extends State<ConnectGuide> {
  bool _checking = false;

  Future<void> _checkAgain() async {
    if (_checking) return;
    setState(() => _checking = true);
    try {
      await widget.onCheckAgain();
    } finally {
      if (mounted) setState(() => _checking = false);
    }
  }

  @override
  Widget build(BuildContext context) {
    final l10n = AppLocalizations.of(context);
    final theme = Theme.of(context);
    final steps = <(String, String)>[
      (l10n.connectGuideStep1Title, l10n.connectGuideStep1Detail),
      (l10n.connectGuideStep2Title, l10n.connectGuideStep2Detail),
      (l10n.connectGuideStep3Title, l10n.connectGuideStep3Detail),
    ];
    return Column(
      children: [
        Expanded(
          child: LayoutBuilder(
            builder: (context, constraints) {
              // The guide sits in the middle of the room above the button
              // instead of being pushed to the top of it, so the panel has
              // no hole under the last step. The column still scrolls when
              // a translation needs more room than the panel has.
              final viewport = constraints.maxHeight - 4.h;
              return SingleChildScrollView(
                padding: EdgeInsets.fromLTRB(20.w, 0, 20.w, 4.h),
                child: ConstrainedBox(
                  constraints: BoxConstraints(minHeight: viewport),
                  child: Column(
                    crossAxisAlignment: CrossAxisAlignment.stretch,
                    mainAxisAlignment: MainAxisAlignment.center,
                    children: [
                      _Header(
                        headline: l10n.noDevices,
                        subtitle: l10n.connectGuideSubtitle,
                      ),
                      SizedBox(height: 22.h),
                      for (final (index, step) in steps.indexed) ...[
                        if (index > 0) SizedBox(height: 18.h),
                        _Step(
                          number: index + 1,
                          title: step.$1,
                          detail: step.$2,
                        ),
                      ],
                    ],
                  ),
                ),
              );
            },
          ),
        ),
        Padding(
          padding: EdgeInsets.fromLTRB(20.w, 8.h, 20.w, 10.h),
          child: FilledButton(
            onPressed: _checkAgain,
            style: FilledButton.styleFrom(
              minimumSize: Size.fromHeight(40.w),
              textStyle: TextStyle(
                fontSize: 13.sp,
                fontWeight: FontWeight.w600,
              ),
            ),
            child: _checking
                ? SizedBox(
                    width: 16.w,
                    height: 16.w,
                    child: CircularProgressIndicator(
                      strokeWidth: 2.w,
                      color: theme.colorScheme.onPrimary,
                    ),
                  )
                : Text(l10n.connectGuideCheckAgain),
          ),
        ),
      ],
    );
  }
}

/// The icon, the headline and the line that explains what the guide is for.
class _Header extends StatelessWidget {
  const _Header({required this.headline, required this.subtitle});

  final String headline;
  final String subtitle;

  @override
  Widget build(BuildContext context) {
    final theme = Theme.of(context);
    return Column(
      crossAxisAlignment: CrossAxisAlignment.stretch,
      children: [
        const Center(child: _SearchingIcon()),
        SizedBox(height: 14.h),
        Text(
          headline,
          textAlign: TextAlign.center,
          style: TextStyle(
            fontSize: 15.sp,
            fontWeight: FontWeight.w600,
            height: 1.2,
            color: theme.colorScheme.onSurface,
          ),
        ),
        SizedBox(height: 5.h),
        Text(
          subtitle,
          textAlign: TextAlign.center,
          style: TextStyle(
            fontSize: 12.5.sp,
            height: 1.4,
            color: theme.colorScheme.onSurfaceVariant,
          ),
        ),
      ],
    );
  }
}

/// The phone at the top of the guide.
///
/// The halo expands and fades while no device is connected: the app is
/// looking for one, and the phone appears the moment the user turns USB
/// debugging on.
class _SearchingIcon extends StatefulWidget {
  const _SearchingIcon();

  @override
  State<_SearchingIcon> createState() => _SearchingIconState();
}

class _SearchingIconState extends State<_SearchingIcon>
    with SingleTickerProviderStateMixin {
  /// The diameter of the circle holding the icon.
  static final double _badgeSize = 60.w;

  /// The size of the box the halo is drawn in.
  static final double _haloSize = 96.w;

  late final AnimationController _controller = AnimationController(
    vsync: this,
    duration: const Duration(milliseconds: 2600),
  );

  @override
  void didChangeDependencies() {
    super.didChangeDependencies();
    // The halo is decoration on top of the information, so it stays still
    // when the system asks for less motion.
    if (MediaQuery.disableAnimationsOf(context)) {
      _controller
        ..stop()
        ..value = 0;
    } else if (!_controller.isAnimating) {
      _controller.repeat();
    }
  }

  @override
  void dispose() {
    _controller.dispose();
    super.dispose();
  }

  @override
  Widget build(BuildContext context) {
    final color = Theme.of(context).colorScheme.primary;
    return SizedBox(
      width: _haloSize,
      height: _haloSize,
      child: Stack(
        alignment: Alignment.center,
        children: [
          AnimatedBuilder(
            animation: _controller,
            builder: (context, _) => CustomPaint(
              size: Size(_haloSize, _haloSize),
              painter: _HaloPainter(
                progress: _controller.value,
                color: color,
              ),
            ),
          ),
          Container(
            width: _badgeSize,
            height: _badgeSize,
            alignment: Alignment.center,
            decoration: BoxDecoration(
              color: Theme.of(context).colorScheme.primaryContainer,
              shape: BoxShape.circle,
            ),
            child: Icon(
              Icons.usb,
              size: 30.w,
              color: Theme.of(context).colorScheme.onPrimaryContainer,
            ),
          ),
        ],
      ),
    );
  }
}

/// The ring that grows out of the phone icon and fades away again.
class _HaloPainter extends CustomPainter {
  const _HaloPainter({required this.progress, required this.color});

  final double progress;
  final Color color;

  @override
  void paint(Canvas canvas, Size size) {
    final center = size.center(Offset.zero);
    final inner = _SearchingIconState._badgeSize / 2;
    final radius = inner + (size.width / 2 - inner) * progress;
    // The sine keeps the ring invisible at both ends of the cycle, so the
    // restart does not flash.
    final fade = math.sin(math.pi * progress);
    canvas.drawCircle(
      center,
      radius,
      Paint()
        ..style = PaintingStyle.stroke
        ..strokeWidth = 1.5.w
        ..color = color.withValues(alpha: 0.35 * fade),
    );
  }

  @override
  bool shouldRepaint(_HaloPainter oldDelegate) =>
      oldDelegate.progress != progress || oldDelegate.color != color;
}

/// One step of the guide: a numbered badge next to a short title and the
/// detail that explains it.
class _Step extends StatelessWidget {
  const _Step({
    required this.number,
    required this.title,
    required this.detail,
  });

  final int number;
  final String title;
  final String detail;

  @override
  Widget build(BuildContext context) {
    final theme = Theme.of(context);
    return Row(
      crossAxisAlignment: CrossAxisAlignment.start,
      children: [
        Container(
          width: 20.w,
          height: 20.w,
          alignment: Alignment.center,
          decoration: BoxDecoration(
            color: theme.colorScheme.primaryContainer,
            shape: BoxShape.circle,
          ),
          child: Text(
            '$number',
            style: TextStyle(
              fontSize: 11.sp,
              fontWeight: FontWeight.w700,
              height: 1,
              color: theme.colorScheme.onPrimaryContainer,
            ),
          ),
        ),
        SizedBox(width: 10.w),
        Expanded(
          child: Column(
            crossAxisAlignment: CrossAxisAlignment.start,
            children: [
              Text(
                title,
                style: TextStyle(
                  fontSize: 13.sp,
                  fontWeight: FontWeight.w600,
                  height: 1.25,
                  color: theme.colorScheme.onSurface,
                ),
              ),
              SizedBox(height: 3.h),
              Text(
                detail,
                style: TextStyle(
                  fontSize: 12.sp,
                  height: 1.4,
                  color: theme.colorScheme.onSurfaceVariant,
                ),
              ),
            ],
          ),
        ),
      ],
    );
  }
}
