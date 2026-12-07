import type { PortalDom } from './dom';
import type { LocalAiModuleResponse, LocalAiModuleSettings, StatusType } from './types';

export function createLocalAiController(deps: {
  dom: PortalDom;
  fetchJson: (path: string, init?: RequestInit) => Promise<LocalAiModuleResponse>;
  notify: (message: string, type?: StatusType) => void;
  updateUi: () => void;
}) {
  let busy = false;
  const { dom } = deps;

  function applySettings(settings?: LocalAiModuleSettings) {
    if (!settings) return;
    dom.transcriptionUrlInput.value = settings.transcription_url;
    dom.transcriptionModelInput.value = settings.transcription_model;
    dom.transcriptionLanguageInput.value = settings.transcription_language ?? '';
    dom.llmUrlInput.value = settings.llm_url;
    dom.llmModelInput.value = settings.llm_model;
    dom.transcriptionKeyInput.value = '';
    dom.transcriptionKeyInput.setAttribute('placeholder', settings.has_transcription_key
      ? 'Key saved; leave blank to keep it' : 'Enter the transcription API key (e.g. Groq)');
    dom.llmKeyInput.value = '';
    dom.llmKeyInput.setAttribute('placeholder', settings.has_llm_key
      ? 'Key saved; leave blank to keep it' : 'Enter the LLM API key');
  }

  async function checkServers() {
    busy = true;
    deps.updateUi();
    deps.notify('Checking AI providers…', 'info');
    try {
      await deps.fetchJson('/api/settings/ai/check', { method: 'POST' });
      for (let attempt = 0; attempt < 100; attempt++) {
        await new Promise(resolve => setTimeout(resolve, 500));
        const data = await deps.fetchJson('/api/runtime/ai');
        if (!data.runtime?.request_in_flight) {
          deps.notify(data.runtime?.last_error_message || data.runtime?.last_status_message || 'Connect Wi-Fi first.',
            data.runtime?.ready ? 'success' : 'warning');
          return;
        }
      }
      deps.notify('Server check is taking longer than expected.', 'warning');
    } catch (error) {
      deps.notify(error instanceof Error ? error.message : 'Server check failed.', 'error');
    } finally {
      busy = false;
      deps.updateUi();
    }
  }

  async function saveSettings() {
    busy = true;
    deps.updateUi();
    try {
      const settings: Record<string, string> = {
        transcription_url: dom.transcriptionUrlInput.value.trim(),
        transcription_model: dom.transcriptionModelInput.value.trim(),
        transcription_language: dom.transcriptionLanguageInput.value.trim().toLowerCase(),
        llm_url: dom.llmUrlInput.value.trim(),
        llm_model: dom.llmModelInput.value.trim(),
      };
      const transcriptionKey = dom.transcriptionKeyInput.value.trim();
      if (transcriptionKey) settings.transcription_key = transcriptionKey;
      const llmKey = dom.llmKeyInput.value.trim();
      if (llmKey) settings.llm_key = llmKey;
      const data = await deps.fetchJson('/api/settings/ai', {
        method: 'POST', headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify(settings),
      });
      applySettings(data.settings);
      deps.notify('AI settings saved.', 'success');
    } catch (error) {
      deps.notify(error instanceof Error ? error.message : 'Could not save settings.', 'error');
    } finally {
      busy = false;
      deps.updateUi();
    }
  }

  async function clearToken() {
    busy = true;
    deps.updateUi();
    try {
      const data = await deps.fetchJson('/api/settings/ai', {
        method: 'POST', headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ transcription_key: '', llm_key: '' }),
      });
      applySettings(data.settings);
      deps.notify('API keys cleared.', 'success');
    } catch (error) {
      deps.notify(error instanceof Error ? error.message : 'Could not clear the keys.', 'error');
    } finally {
      busy = false;
      deps.updateUi();
    }
  }

  return { applySettings, saveSettings, checkServers, clearToken, isBusy: () => busy };
}
