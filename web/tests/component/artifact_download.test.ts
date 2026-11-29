// @vitest-environment jsdom
import { mount } from '@vue/test-utils';
import { defineComponent, h } from 'vue';
import { expect, it, vi } from 'vitest';
import type { ArtifactFileData } from '../../src/api/generated';
import { SESSION_STORE_KEY, type SessionStore } from '../../src/composables/useSession';
import { useArtifactDownload } from '../../src/features/artifacts/useArtifactDownload';

const file: ArtifactFileData = {
  file_id: 'f.1', display_name: 'recording.mcap', size: 9 * 1024 * 1024,
  media_type: 'application/octet-stream', etag: 'test', download_url: '/api/artifacts/a.1/files/f.1',
};

function setup() {
  const head = vi.fn<SessionStore['api']['head']>();
  const request = vi.fn<SessionStore['api']['download']>();
  let download!: ReturnType<typeof useArtifactDownload>;
  const wrapper = mount(defineComponent({
    setup() {
      download = useArtifactDownload();
      return () => h('div');
    },
  }), {
    global: { provide: { [SESSION_STORE_KEY as symbol]: {
      authenticated: true, api: { head, download: request },
    } } },
  });
  return { download, head, request, wrapper };
}

function metadata(size: number) {
  return {
    contentLength: String(size), etag: '"test"', contentType: file.media_type,
    acceptRanges: 'bytes', requestId: null,
  };
}

it('never requests the body of an oversized file without a writable destination', async () => {
  const { download, head, request, wrapper } = setup();
  try {
    head.mockResolvedValue(metadata(file.size));
    expect(await download.downloadFile(file)).toBe(false);
    expect(request).not.toHaveBeenCalled();
    expect(download.error.value?.message).toContain('Large downloads');
  } finally {
    wrapper.unmount();
  }
});

it('a superseded HEAD cannot start a GET or clear the newer busy file', async () => {
  const { download, head, request, wrapper } = setup();
  type Metadata = Awaited<ReturnType<typeof head>>;
  let firstResolved!: (value: Metadata) => void;
  let secondResolved!: (value: Metadata) => void;
  const firstHead = new Promise<Metadata>((resolve) => { firstResolved = resolve; });
  const secondHead = new Promise<Metadata>((resolve) => { secondResolved = resolve; });
  head.mockReturnValueOnce(firstHead).mockReturnValueOnce(secondHead);
  try {
    const first = download.downloadFile(file);
    const second = download.downloadFile({ ...file, file_id: 'f.2' });
    firstResolved(metadata(file.size));
    expect(await first).toBe(false);
    expect(request).not.toHaveBeenCalled();
    expect(download.busyFileId.value).toBe('f.2');
    secondResolved(metadata(file.size));
    expect(await second).toBe(false);
    expect(download.busyFileId.value).toBeNull();
  } finally {
    wrapper.unmount();
  }
});

it('streams a large artifact through the writable destination and checks the exact length', async () => {
  const { download, head, request, wrapper } = setup();
  let stored = 0;
  const finished = vi.fn();
  const blob = vi.spyOn(Response.prototype, 'blob');
  vi.stubGlobal('showSaveFilePicker', async () => ({
    createWritable: async () => new WritableStream<Uint8Array>({
      write(chunk) { stored += chunk.byteLength; },
      close: finished,
    }),
  }));
  let remaining = file.size;
  const body = new ReadableStream<Uint8Array>({
    pull(controller) {
      if (remaining === 0) {
        controller.close();
        return;
      }
      const size = Math.min(remaining, 64 * 1024);
      remaining -= size;
      controller.enqueue(new Uint8Array(size));
    },
  });
  try {
    head.mockResolvedValue(metadata(file.size));
    request.mockResolvedValue(new Response(body, { headers: { ETag: '"test"' } }));
    expect(await download.downloadFile(file)).toBe(true);
    expect(stored).toBe(file.size);
    expect(finished).toHaveBeenCalledOnce();
    expect(blob).not.toHaveBeenCalled();
  } finally {
    blob.mockRestore();
    vi.unstubAllGlobals();
    wrapper.unmount();
  }
});
