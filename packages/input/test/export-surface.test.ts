import { describe, expect, it } from "vitest";
import { parseBarrelExports } from "../../../scripts/parse-barrel-exports";
import * as gamepad from "../src/gamepad";
import gamepadSource from "../src/gamepad.ts?raw";
import * as input from "../src/index";
import indexSource from "../src/index.ts?raw";
import * as keyboard from "../src/keyboard";
import keyboardSource from "../src/keyboard.ts?raw";
import * as pointer from "../src/pointer";
import pointerSource from "../src/pointer.ts?raw";

// Consumers alias this package's source and may mirror these names in ambient declarations, so
// both runtime and erased type exports are pinned.
const VALUE_EXPORTS = `
encodeInputMessage parseInputMessage validateInputMessage InputEncodeError
INPUT_FORMAT INPUT_MAX_EVENTS INPUT_MAX_MESSAGE_BYTES INPUT_MAX_TARGET_HANDLE
INPUT_RECORD_KINDS POINTER_TARGET_KINDS
Key KeyLocation JoyAxis JoyButton MouseButton MouseButtonMask mouseButtonToMask
createInputSession
`
  .trim()
  .split(/\s+/);

const TYPE_EXPORTS = `
InputEncodeErrorCode InputEncodeOptions
ActionRecord JoypadButtonRecord JoypadMotionRecord KeyRecord MagnifyGestureRecord MouseButtonRecord
MouseMotionRecord PanGestureRecord ScreenDragRecord ScreenTouchRecord TargetDeclarationRecord
InputRecord InputRecordKind ModifierFields PointerTargetFields InputVec2
InputByeMessage InputEventsMessage InputHeartbeatMessage InputHelloMessage InputMessage
InputMessageType InputResetMessage InputSyncMessage InputSyncScope
InputErrorCode InputParseError InputParseOk InputParseResult
InputHeldState InputSession InputSessionOptions InputSessionState InputSessionStats InputSink
InputSyncSource
`
  .trim()
  .split(/\s+/);

describe("@scenewire/input export surface", () => {
  it("exports exactly the checked-in value and type lists", () => {
    expect(Object.keys(input).sort()).toEqual([...VALUE_EXPORTS].sort());
    const parsed = parseBarrelExports(indexSource);
    expect(parsed.values.sort()).toEqual([...VALUE_EXPORTS].sort());
    expect(parsed.types.sort()).toEqual([...TYPE_EXPORTS].sort());
  });

  it("names every record kind once", () => {
    expect(new Set(input.INPUT_RECORD_KINDS).size).toBe(
      input.INPUT_RECORD_KINDS.length,
    );
    for (const kind of input.POINTER_TARGET_KINDS)
      expect(input.INPUT_RECORD_KINDS).toContain(kind);
  });
});

const GAMEPAD_VALUE_EXPORTS = `
createGamepadCapture latched LATCH_PRESS LATCH_RELEASE padLockName STANDARD_GAMEPAD_MAP
`
  .trim()
  .split(/\s+/);

const GAMEPAD_TYPE_EXPORTS = `
GamepadButtonSnapshot GamepadSnapshot StandardGamepadView GamepadNonStandardPolicy GamepadPadsMode
GamepadRecord GamepadClaim GamepadLockManager GamepadEventTarget GamepadVisibilitySource
GamepadCaptureOptions GamepadCapture
`
  .trim()
  .split(/\s+/);

describe("@scenewire/input/gamepad export surface", () => {
  it("exports exactly the checked-in value list", () => {
    expect(Object.keys(gamepad).sort()).toEqual(
      [...GAMEPAD_VALUE_EXPORTS].sort(),
    );
    // Declared in place rather than re-exported, so read the declarations themselves.
    const declared = (kinds: string) =>
      [
        ...gamepadSource.matchAll(
          new RegExp(`^export (?:${kinds}) (\\w+)`, "gm"),
        ),
      ]
        .map((match) => match[1])
        .sort();
    expect(declared("const|function")).toEqual(
      [...GAMEPAD_VALUE_EXPORTS].sort(),
    );
    expect(declared("interface|type")).toEqual(
      [...GAMEPAD_TYPE_EXPORTS].sort(),
    );
  });
});

const KEYBOARD_VALUE_EXPORTS = `
createKeyboardCapture isActivationTarget isTextEntryElement
keyLocationFromCode keyRecordFromDom physicalKeycodeFromCode releaseKeyRecord
`
  .trim()
  .split(/\s+/);

const KEYBOARD_TYPE_EXPORTS = `
FocusedElementLike KeyboardCapture KeyboardCaptureOptions KeyboardCaptureStats KeyboardDropReason
KeyboardEventLike KeyboardLayoutSource KeyboardPreventDefault
KeyEventTargetLike KeyVisibilitySource
DomKeyEvent KeyboardLayoutLike KeyRecordOptions
`
  .trim()
  .split(/\s+/);

describe("@scenewire/input/keyboard export surface", () => {
  it("exports exactly the checked-in value and type lists", () => {
    expect(Object.keys(keyboard).sort()).toEqual(
      [...KEYBOARD_VALUE_EXPORTS].sort(),
    );
    const parsed = parseBarrelExports(keyboardSource);
    expect(parsed.values.sort()).toEqual([...KEYBOARD_VALUE_EXPORTS].sort());
    expect(parsed.types.sort()).toEqual([...KEYBOARD_TYPE_EXPORTS].sort());
  });
});

const POINTER_VALUE_EXPORTS = `
createPointerCapture objectFitMapper
`
  .trim()
  .split(/\s+/);

const POINTER_TYPE_EXPORTS = `
PointerCapture PointerCaptureMode PointerCaptureOptions PointerCaptureStats PointerDropReason
PointerEventLike PointerEventTargetLike PointerStageLike
PointerTargetsMode PointerVisibilitySource WheelEventLike
PointerGesture PointerGestureDecision PointerGestureKind PointerGestureOptions
PointerTargetHit PointerTargetIdentity PointerTargetResolver
PointerBox PointerMap PointerObjectFit PointerObjectPosition PointerPoint PointerPresentationSize
`
  .trim()
  .split(/\s+/);

describe("@scenewire/input/pointer export surface", () => {
  it("exports exactly the checked-in value and type lists", () => {
    expect(Object.keys(pointer).sort()).toEqual(
      [...POINTER_VALUE_EXPORTS].sort(),
    );
    const parsed = parseBarrelExports(pointerSource);
    expect(parsed.values.sort()).toEqual([...POINTER_VALUE_EXPORTS].sort());
    expect(parsed.types.sort()).toEqual([...POINTER_TYPE_EXPORTS].sort());
  });
});
