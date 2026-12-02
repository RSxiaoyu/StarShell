import { common, wantAgent, WantAgent } from '@kit.AbilityKit';
import { backgroundTaskManager } from '@kit.BackgroundTasksKit';
import { BusinessError } from '@kit.BasicServicesKit';
import { hilog } from '@kit.PerformanceAnalysisKit';

const DOMAIN = 0x0000;
const TAG = 'StarShell';
const ENTRY_ABILITY = 'EntryAbility';
/** Minimum delay between two failed requests, so a failing device logs once instead of spamming. */
const RETRY_DELAY_MS = 30000;

/**
 * Keeps live terminal sessions running while the app is in the background.
 *
 * Only DATA_TRANSFER is requested: on phone/tablet, TASK_KEEPING needs the ACL permission
 * ohos.permission.KEEP_BACKGROUND_RUNNING_SYSTEM (not grantable to a normal HAP), while
 * DATA_TRANSFER needs only the normal permission ohos.permission.KEEP_BACKGROUND_RUNNING.
 *
 * A continuous task is requested only while backgrounded with at least one live session, and
 * released on foreground, when the last session exits, or on ability destroy.
 */
export class BackgroundKeepAlive {
  private static context: common.UIAbilityContext | undefined = undefined;
  private static bundleName: string = '';
  private static agent: WantAgent | undefined = undefined;
  private static cancelCallback: ((info: backgroundTaskManager.ContinuousTaskCancelInfo) => void) | undefined = undefined;
  private static inBackground: boolean = false;
  private static liveSessions: number = 0;
  private static running: boolean = false;
  private static starting: boolean = false;
  private static nextRetryAt: number = 0;

  /** Wires the ability context once and starts watching for system cancellations. */
  static init(context: common.UIAbilityContext): void {
    BackgroundKeepAlive.context = context;
    BackgroundKeepAlive.bundleName = BackgroundKeepAlive.resolveBundleName(context);
    BackgroundKeepAlive.registerCancelListener();
    BackgroundKeepAlive.reconcile();
  }

  /** The bundle name comes from the ability context instead of being hard-coded. */
  private static resolveBundleName(context: common.UIAbilityContext): string {
    try {
      return context.abilityInfo.bundleName;
    } catch (err) {
      const error = err as BusinessError;
      hilog.warn(DOMAIN, TAG, 'bundle name lookup failed: code=%{public}d message=%{public}s',
        error.code, error.message);
      return '';
    }
  }

  static setBackground(inBackground: boolean): void {
    BackgroundKeepAlive.inBackground = inBackground;
    BackgroundKeepAlive.reconcile();
  }

  static setLiveSessions(count: number): void {
    BackgroundKeepAlive.liveSessions = count;
    BackgroundKeepAlive.reconcile();
  }

  /** Releases the continuous task (if any) and forgets the ability context. */
  static release(): void {
    BackgroundKeepAlive.inBackground = false;
    BackgroundKeepAlive.liveSessions = 0;
    BackgroundKeepAlive.stop();
    BackgroundKeepAlive.running = false;
    BackgroundKeepAlive.offCancelListener();
    BackgroundKeepAlive.context = undefined;
    BackgroundKeepAlive.bundleName = '';
    BackgroundKeepAlive.agent = undefined;
  }

  private static needed(): boolean {
    return BackgroundKeepAlive.inBackground && BackgroundKeepAlive.liveSessions > 0;
  }

  /** Requests or releases the continuous task to match the current lifecycle/session state. */
  private static reconcile(): void {
    if (BackgroundKeepAlive.running) {
      if (!BackgroundKeepAlive.needed()) {
        BackgroundKeepAlive.stop();
      }
      return;
    }
    if (BackgroundKeepAlive.starting || !BackgroundKeepAlive.needed()) {
      return;
    }
    BackgroundKeepAlive.start();
  }

  private static start(): void {
    const context = BackgroundKeepAlive.context;
    if (context === undefined || BackgroundKeepAlive.starting || BackgroundKeepAlive.running) {
      return;
    }
    if (Date.now() < BackgroundKeepAlive.nextRetryAt) {
      return;
    }
    BackgroundKeepAlive.starting = true;
    BackgroundKeepAlive.request(context).catch((err: BusinessError) => {
      // request() handles its own errors; this only guards the state cleanup.
      hilog.error(DOMAIN, TAG, 'continuous task request crashed: code=%{public}d message=%{public}s',
        err.code, err.message);
    });
  }

  /** Requests the task once; the notification's want agent (built once) reopens EntryAbility. */
  private static async request(context: common.UIAbilityContext): Promise<void> {
    try {
      const bundleName = BackgroundKeepAlive.bundleName;
      if (bundleName.length === 0) {
        BackgroundKeepAlive.nextRetryAt = Date.now() + RETRY_DELAY_MS;
        hilog.error(DOMAIN, TAG, 'continuous task skipped: bundle name unavailable');
        return;
      }
      let agent = BackgroundKeepAlive.agent;
      if (agent === undefined) {
        const info: wantAgent.WantAgentInfo = {
          wants: [
            {
              bundleName: bundleName,
              abilityName: ENTRY_ABILITY
            }
          ],
          actionType: wantAgent.OperationType.START_ABILITY,
          requestCode: 0,
          wantAgentFlags: [wantAgent.WantAgentFlags.UPDATE_PRESENT_FLAG]
        };
        agent = await wantAgent.getWantAgent(info);
        BackgroundKeepAlive.agent = agent;
      }
      await backgroundTaskManager.startBackgroundRunning(context,
        backgroundTaskManager.BackgroundMode.DATA_TRANSFER, agent);
      BackgroundKeepAlive.running = true;
      hilog.info(DOMAIN, TAG, 'continuous task started (dataTransfer)');
    } catch (err) {
      const error = err as BusinessError;
      BackgroundKeepAlive.nextRetryAt = Date.now() + RETRY_DELAY_MS;
      hilog.error(DOMAIN, TAG, 'continuous task start failed: code=%{public}d message=%{public}s',
        error.code, error.message);
    } finally {
      BackgroundKeepAlive.starting = false;
      if (BackgroundKeepAlive.running && !BackgroundKeepAlive.needed()) {
        BackgroundKeepAlive.stop();
      }
    }
  }

  private static stop(): void {
    const context = BackgroundKeepAlive.context;
    if (!BackgroundKeepAlive.running || context === undefined) {
      return;
    }
    BackgroundKeepAlive.running = false;
    backgroundTaskManager.stopBackgroundRunning(context).then(() => {
      hilog.info(DOMAIN, TAG, 'continuous task stopped');
    }).catch((err: BusinessError) => {
      hilog.warn(DOMAIN, TAG, 'continuous task stop failed: code=%{public}d message=%{public}s', err.code, err.message);
    });
  }

  private static registerCancelListener(): void {
    if (BackgroundKeepAlive.cancelCallback !== undefined) {
      return;
    }
    const callback = (info: backgroundTaskManager.ContinuousTaskCancelInfo): void => {
      BackgroundKeepAlive.running = false;
      BackgroundKeepAlive.nextRetryAt = Date.now() + RETRY_DELAY_MS;
      hilog.warn(DOMAIN, TAG, 'continuous task cancelled: id=%{public}d reason=%{public}d', info.id, info.reason);
    };
    BackgroundKeepAlive.cancelCallback = callback;
    try {
      backgroundTaskManager.on('continuousTaskCancel', callback);
    } catch (err) {
      BackgroundKeepAlive.cancelCallback = undefined;
      const error = err as BusinessError;
      hilog.warn(DOMAIN, TAG, 'continuousTaskCancel subscribe failed: code=%{public}d message=%{public}s',
        error.code, error.message);
    }
  }

  private static offCancelListener(): void {
    const callback = BackgroundKeepAlive.cancelCallback;
    if (callback === undefined) {
      return;
    }
    BackgroundKeepAlive.cancelCallback = undefined;
    try {
      backgroundTaskManager.off('continuousTaskCancel', callback);
    } catch (err) {
      // Best effort: the ability is being destroyed.
    }
  }
}
