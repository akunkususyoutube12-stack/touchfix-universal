#!/bin/sh
# Fake "dumpsys input" mimicking Android 11 layout.
# FAKE_DUMP_MODE: ok | nolive | mismatch | disabled | absent | noformat
# FAKE_ABSENT_N: number of first calls in which the virtual device is missing
MODE=${FAKE_DUMP_MODE:-ok}
CNT=${FAKE_DUMP_COUNTER:-/tmp/fake_dumpsys_count}
n=0; [ -f "$CNT" ] && n=$(cat "$CNT"); n=$((n+1)); echo $n > "$CNT"
OURS=1
if [ -n "$FAKE_ABSENT_N" ] && [ "$n" -le "$FAKE_ABSENT_N" ]; then OURS=0; fi
[ "$MODE" = absent ] && OURS=0
XS="1.000"; [ "$MODE" = mismatch ] && XS="0.500"
TM="DIRECT"; [ "$MODE" = disabled ] && TM="DISABLED"

touchblock() { # $1=id $2=name $3=xscale $4=mode
cat <<EOF
  Device $1: $2
    EventHub Devices: [ $1 ]
    Generation: 9
    IsExternal: false
    AssociatedDisplayPort: <none>
    HasMic:     false
    Sources: 0x00001103
    KeyboardType: 1
    ControllerNum: 0
    Motion Ranges:
      X: source=0x00001002, min=0.000, max=1079.000, flat=0.000, fuzz=0.000, resolution=0.000
      Y: source=0x00001002, min=0.000, max=2399.000, flat=0.000, fuzz=0.000, resolution=0.000
    Keyboard Input Mapper:
      Parameters:
        OrientationAware: false
        HandlesKeyRepeat: false
      KeyboardType: 1
      Orientation: 0
    Touch Input Mapper (mode - $4):
      Parameters:
        GestureMode: multi-touch
        DeviceType: touchScreen
        AssociatedDisplay: hasAssociatedDisplay=true, isExternal=false, displayId=''
        OrientationAware: true
      Raw Touch Axes:
        X: min=0, max=1079, flat=0, fuzz=0, resolution=0
        Y: min=0, max=2399, flat=0, fuzz=0, resolution=0
        TrackingId: min=0, max=15, flat=0, fuzz=0, resolution=0
      Viewport INTERNAL: displayId=0, uniqueId=local:4630946213010294401, port=129, orientation=0, logicalFrame=[0, 0, 1080, 2400], physicalFrame=[0, 0, 1080, 2400], deviceSize=[1080, 2400], isActive=[1]
      SurfaceOrientation: 0
      Translation and Scaling Factors:
        XTranslate: 0.000
        YTranslate: 0.000
        XScale: $3
        YScale: 1.000
        XPrecision: 1.000
        YPrecision: 1.000
EOF
}

cat <<EOF
INPUT MANAGER (dumpsys input)

Input Manager State:
  Interactive: true
Event Hub State:
  BuiltInKeyboardId: -2
  Devices:
    -1: Virtual
      Classes: 0x40000023
    3: fts_ts
      Classes: 0x00000015
      Path: /dev/input/event3
Input Reader State (Nums of device: 3):
  Device -1: Virtual
    EventHub Devices: [ -1 ]
    Generation: 2
    IsExternal: false
EOF
touchblock 7 fts_ts 1.000 DIRECT
[ "$OURS" = 1 ] && touchblock 12 touchfix-ts "$XS" "$TM"
cat <<EOF
  Device 5: gpio-keys
    EventHub Devices: [ 1 ]
    Generation: 4
    IsExternal: false
  Configuration:
    ExcludedDeviceNames: []
Input Classifier State:
  Motion Classifier:
    <nullptr>
Input Dispatcher State:
  DispatchEnabled: true
  DispatchFrozen: false
EOF
case "$MODE" in
  noformat) echo "  RecentQueue: <empty>";;
  nolive)
    echo "  RecentQueue: length=2"
    echo "    KeyEvent(deviceId=5, eventTime=1, source=0x00000101, displayId=-1, action=DOWN, flags=0x00000008, keyCode=25(KEYCODE_VOLUME_DOWN), scanCode=114, metaState=0x00000000, repeatCount=0), policyFlags=0x62000000, age=2000.0ms"
    echo "    MotionEvent(deviceId=7, source=0x00001002, displayId=0, action=UP, actionButton=0x00000000, flags=0x00000000, pointers=[0: (540.0, 1200.0)]), policyFlags=0x62000000, age=5000.0ms";;
  *)
    echo "  RecentQueue: length=2"
    echo "    MotionEvent(deviceId=12, source=0x00001002, displayId=0, action=DOWN, actionButton=0x00000000, flags=0x00000000, pointers=[0: (540.0, 1200.0)]), policyFlags=0x62000000, age=153.2ms"
    echo "    MotionEvent(deviceId=12, source=0x00001002, displayId=0, action=UP, actionButton=0x00000000, flags=0x00000000, pointers=[0: (540.0, 1200.0)]), policyFlags=0x62000000, age=80.1ms";;
esac
echo "Input Manager State:"
echo "  Interactive: true"
