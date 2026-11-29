import { onScopeDispose, ref, watch } from 'vue';
import type { ArtifactFileData } from '../../api/generated';
import { ApiFailure } from '../../api/errors';
import { useSessionStore } from '../../composables/useSession';

const MAX_BUFFERED_BYTES = 8 * 1024 * 1024;

type SaveFilePicker = (options: { suggestedName: string }) => Promise<{
  createWritable(): Promise<WritableStream<Uint8Array>>;
}>;

function downloadFailure(message: string, kind: 'validation' | 'network' = 'validation'): ApiFailure {
  return new ApiFailure({
    message, kind, httpStatus: null, requestId: null, retryAfterMs: null, apiError: null,
  });
}

function saveSmallFile(blob: Blob, name: string): void {
  const url = URL.createObjectURL(blob);
  const anchor = document.createElement('a');
  try {
    anchor.href = url;
    anchor.download = name;
    anchor.rel = 'noopener';
    document.body.appendChild(anchor);
    anchor.click();
  } finally {
    anchor.remove();
    // The browser consumes the href after the click handler returns.
    globalThis.setTimeout(() => URL.revokeObjectURL(url), 0);
  }
}

export function useArtifactDownload() {
  const session = useSessionStore();
  const busyFileId = ref<string | null>(null);
  const error = ref<ApiFailure | null>(null);
  const notice = ref<string | null>(null);
  let activeController: AbortController | null = null;

  function abortPreflight(): void {
    const previous = activeController;
    activeController = null;
    busyFileId.value = null;
    previous?.abort();
  }

  watch(() => session.authenticated, (authenticated) => {
    if (!authenticated) abortPreflight();
  }, { flush: 'sync' });
  onScopeDispose(abortPreflight);

  async function downloadFile(file: ArtifactFileData): Promise<boolean> {
    abortPreflight();
    error.value = null;
    notice.value = null;
    // Opaque identifiers use one segment each. Reject traversal, encoding and redirects.
    if (!/^\/api\/artifacts\/[A-Za-z0-9_.-]+\/files\/[A-Za-z0-9_.-]+$/.test(file.download_url) ||
        file.download_url.split('/').some((segment) => segment === '.' || segment === '..')) {
      error.value = downloadFailure('Refused invalid artifact download URL');
      return false;
    }

    const controller = new AbortController();
    const signal = controller.signal;
    activeController = controller;
    busyFileId.value = file.file_id;
    let body: ReadableStream<Uint8Array> | null = null;
    try {
      // The picker requires transient user activation, so request it before HEAD.
      // A selection alone does not open, truncate or write the destination.
      const picker = (window as Window & { showSaveFilePicker?: SaveFilePicker }).showSaveFilePicker;
      const destination = file.size > MAX_BUFFERED_BYTES
        ? await picker?.call(window, { suggestedName: file.display_name })
        : undefined;
      signal.throwIfAborted();
      const head = await session.api.head(file.download_url, signal);
      signal.throwIfAborted();
      const length = head.contentLength === null ? NaN : Number(head.contentLength);
      if (!Number.isSafeInteger(length) || length < 0 || length !== file.size || head.etag !== `"${file.etag}"`) {
        throw downloadFailure('Artifact metadata changed. Refresh the artifact before downloading.');
      }
      if (!destination && length > MAX_BUFFERED_BYTES) {
        throw downloadFailure('Large downloads require browser support for saving directly to a file.');
      }

      const response = await session.api.download(file.download_url, signal);
      body = response.body;
      signal.throwIfAborted();
      if (response.headers.get('ETag') !== head.etag || !body) {
        throw downloadFailure('Artifact changed or became unavailable during download.');
      }

      let received = 0;
      const checked = new TransformStream<Uint8Array, Uint8Array>({
        transform(chunk, output) {
          received += chunk.byteLength;
          if (received > length) throw downloadFailure('Artifact exceeded its declared size.');
          output.enqueue(chunk);
        },
        flush() {
          if (received !== length) throw downloadFailure('Artifact ended before its declared size.');
        },
      });
      if (destination) {
        const writable = await destination.createWritable();
        await body.pipeThrough(checked, { signal }).pipeTo(writable, { signal });
      } else {
        const blob = await new Response(body.pipeThrough(checked, { signal }), {
          headers: { 'Content-Type': file.media_type },
        }).blob();
        signal.throwIfAborted();
        saveSmallFile(blob, file.display_name);
      }
      if (activeController !== controller) return false;
      notice.value = 'Download completed.';
      return true;
    } catch (err) {
      if (!signal.aborted && activeController === controller &&
          !(err instanceof DOMException && err.name === 'AbortError')) {
        error.value = err instanceof ApiFailure
          ? err
          : downloadFailure(err instanceof Error ? err.message : 'Download failed', 'network');
      }
      return false;
    } finally {
      if (body && !body.locked) void body.cancel().catch(() => undefined);
      if (activeController === controller) {
        activeController = null;
        busyFileId.value = null;
      }
    }
  }

  return { busyFileId, error, notice, downloadFile, abortPreflight };
}
