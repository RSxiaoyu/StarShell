export interface TabInfo {
  id: number;
  active: boolean;
  alive: boolean;
}

@ObservedV2
export class AppPreferences {
  @Trace fontScale: number = 1.0;
  @Trace cursorStyle: number = 0;
}

@ObservedV2
export class RuntimeShellState {
  @Trace safeTop: number = 0;
  @Trace safeBottom: number = 0;
  @Trace safeLeft: number = 0;
  @Trace safeRight: number = 0;
  @Trace keyboardVisible: boolean = false;
  /** Soft keyboard height in surface px; the terminal grid insets by it. */
  @Trace keyboardHeightPx: number = 0;
  /** Soft keyboard height in vp; the key bar rides above the keyboard. */
  @Trace keyboardHeightVp: number = 0;
  @Trace rootfsStaged: boolean = false;
  /** Non-empty when the bundled rootfs asset is missing or extraction failed; surfaced as a toast. */
  @Trace rootfsError: string = '';
}

@ObservedV2
export class SessionListState {
  @Trace tabs: TabInfo[] = [];
}