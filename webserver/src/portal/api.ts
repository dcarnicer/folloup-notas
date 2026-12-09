import { API_HEADERS } from './constants';
import type {
  AudioStatusResponse,
  BootstrapResponse,
  DisplayStatusResponse,
  EffectsStatusResponse,
  LocalAiModuleResponse,
  OpenAiModuleResponse,
  PortalResponse,
  PowerRuntimeStatus,
  SleepStatusResponse,
  TalkingClockModuleResponse,
  TimeRuntimeStatus,
  TimeSettingsResponse,
  TimezoneListResponse,
  UpdateRuntimeResponse,
  XiaozhiModuleResponse,
} from './types';

// Bounded so a request never hangs forever: the device restarts Wi-Fi right after the
// portal saves credentials, which drops the AP mid-poll on the phone.
const REQUEST_TIMEOUT_MS = 10000;

export async function fetchApiJson<T>(path: string, init?: RequestInit): Promise<T> {
  const controller = new AbortController();
  const timeout = setTimeout(() => controller.abort(), REQUEST_TIMEOUT_MS);
  let response: Response;
  try {
    response = await fetch(path, {
      cache: 'no-store',
      ...init,
      // Own signal so the timeout applies even when the caller passes none.
      signal: controller.signal,
      headers: {
        ...API_HEADERS,
        ...(init?.headers || {}),
      },
    });
  } catch (error) {
    if (controller.signal.aborted) {
      throw new Error(
        `Request timed out: ${path}. The device may be restarting Wi-Fi — ` +
          'wait ~30-60 s and reload this page.'
      );
    }
    throw error;
  } finally {
    clearTimeout(timeout);
  }

  const contentType = response.headers.get('content-type') || '';
  const bodyText = await response.text();

  if (!contentType.includes('application/json')) {
    throw new Error(
      `Unexpected response for ${path}. ` +
        'Make sure you are connected to the device AP and loading the portal from the ESP32.'
    );
  }

  const data = JSON.parse(bodyText) as { success?: boolean; message?: string };
  if (!response.ok || data.success !== true) {
    throw new Error(data.message || 'Request failed.');
  }

  return data as T;
}

export const fetchPortalJson = (path: string, init?: RequestInit) =>
  fetchApiJson<PortalResponse>(path, init);
export const fetchTimeSettingsJson = (path: string, init?: RequestInit) =>
  fetchApiJson<TimeSettingsResponse>(path, init);
export const fetchTimeRuntimeJson = (path: string, init?: RequestInit) =>
  fetchApiJson<{ success: boolean; message?: string; runtime?: TimeRuntimeStatus }>(path, init);
export const fetchPowerRuntimeJson = (path: string, init?: RequestInit) =>
  fetchApiJson<{ success: boolean; message?: string; runtime?: PowerRuntimeStatus }>(path, init);
export const fetchUpdateRuntimeJson = (path: string, init?: RequestInit) =>
  fetchApiJson<UpdateRuntimeResponse>(path, init);
export const fetchAudioStatusJson = (path: string, init?: RequestInit) =>
  fetchApiJson<AudioStatusResponse>(path, init);
export const fetchDisplayStatusJson = (path: string, init?: RequestInit) =>
  fetchApiJson<DisplayStatusResponse>(path, init);
export const fetchSleepStatusJson = (path: string, init?: RequestInit) =>
  fetchApiJson<SleepStatusResponse>(path, init);
export const fetchBootstrapJson = (path: string, init?: RequestInit) =>
  fetchApiJson<BootstrapResponse>(path, init);
export const fetchEffectsJson = (path: string, init?: RequestInit) =>
  fetchApiJson<EffectsStatusResponse>(path, init);
export const fetchTalkingClockModuleJson = (path: string, init?: RequestInit) =>
  fetchApiJson<TalkingClockModuleResponse>(path, init);
export const fetchLocalAiModuleJson = (path: string, init?: RequestInit) =>
  fetchApiJson<LocalAiModuleResponse>(path, init);
export const fetchOpenAiModuleJson = (path: string, init?: RequestInit) =>
  fetchApiJson<OpenAiModuleResponse>(path, init);
export const fetchXiaozhiModuleJson = (path: string, init?: RequestInit) =>
  fetchApiJson<XiaozhiModuleResponse>(path, init);
export const fetchTimezoneListJson = (path: string, init?: RequestInit) =>
  fetchApiJson<TimezoneListResponse>(path, init);
