export interface HeldFrame {
  seq: number;
  hostFrame: number;
  width: number;
  height: number;
  rgba: Uint8Array<ArrayBuffer>;
}

/** Read once, synchronously after the draw while the default framebuffer is still valid. */
export function readHeldFrame(
  gl: WebGL2RenderingContext | null,
  seq: number,
  hostFrame: number,
): HeldFrame {
  if (!gl || gl.isContextLost())
    throw new Error("held frame has no WebGL2 context");
  const width = gl.drawingBufferWidth;
  const height = gl.drawingBufferHeight;
  const stride = width * 4;
  const rgba = new Uint8Array(stride * height);
  const readFramebuffer = gl.getParameter(
    gl.READ_FRAMEBUFFER_BINDING,
  ) as WebGLFramebuffer | null;
  if (readFramebuffer) gl.bindFramebuffer(gl.READ_FRAMEBUFFER, null);
  try {
    gl.readPixels(0, 0, width, height, gl.RGBA, gl.UNSIGNED_BYTE, rgba);
  } finally {
    if (readFramebuffer)
      gl.bindFramebuffer(gl.READ_FRAMEBUFFER, readFramebuffer);
  }
  const error = gl.getError();
  if (error !== gl.NO_ERROR)
    throw new Error(`held frame readPixels failed with WebGL error ${error}`);

  // WebGL's first row is the bottom of the frame. Give consumers top-down RGBA.
  const row = new Uint8Array(stride);
  for (let y = 0; y < Math.floor(height / 2); y++) {
    const top = y * stride;
    const bottom = (height - 1 - y) * stride;
    row.set(rgba.subarray(top, top + stride));
    rgba.copyWithin(top, bottom, bottom + stride);
    rgba.set(row, bottom);
  }
  return { seq, hostFrame, width, height, rgba };
}
