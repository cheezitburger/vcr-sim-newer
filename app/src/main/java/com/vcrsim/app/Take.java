package com.vcrsim.app;

import android.content.Context;
import android.net.Uri;

final class Take {
    final Uri uri;
    final double durationSec;
    private final long handle;
    private final VideoDecoder dec;

    Take(Context ctx, Uri uri, boolean loop, boolean fit, long tape) throws Exception {
        this.uri = uri;
        handle = Native.create();
        try {
            dec = new VideoDecoder(ctx, uri, loop, handle, fit);
        } catch (Exception e) {
            Native.destroy(handle);
            throw e;
        }
        durationSec = dec.durationSec;
        dec.start();
        Native.recordOver(tape, handle);
    }

    void close() {
        Native.closeSource(handle);
    }

    void free() {
        close();
        dec.stop();
        Native.destroy(handle);
    }
}
