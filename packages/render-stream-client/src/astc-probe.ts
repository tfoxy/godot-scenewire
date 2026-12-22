/** A 4x4 LDR void-extent block: one constant opaque white colour, valid in every ASTC decoder. */
const WHITE_BLOCK = new Uint8Array([
  0xfc, 0xfd, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
  0xff, 0xff, 0xff,
]);
const RGBA_ASTC_4x4 = 0x93b0;
/** A context holds at most one flag per error code. */
const MAX_STALE_ERRORS = 8;

/** Upload one ASTC block to a scratch texture and read its `getError`. A context can list the
 * extension and still reject the upload. Errors left by earlier calls are read off first. False: do not use ASTC. A lost context proves nothing,
 * so it answers true; its restore probes again. */
export function probeAstc(gl: WebGL2RenderingContext): boolean {
  if (gl.getExtension("WEBGL_compressed_texture_astc") === null)
    return gl.isContextLost();
  const bound = gl.getParameter(gl.TEXTURE_BINDING_2D) as WebGLTexture | null;
  const texture = gl.createTexture();
  gl.bindTexture(gl.TEXTURE_2D, texture);
  for (let i = 0; i < MAX_STALE_ERRORS; i++)
    if (gl.getError() === gl.NO_ERROR) break;
  gl.compressedTexImage2D(
    gl.TEXTURE_2D,
    0,
    RGBA_ASTC_4x4,
    4,
    4,
    0,
    WHITE_BLOCK,
  );
  const error = gl.getError();
  gl.bindTexture(gl.TEXTURE_2D, bound);
  gl.deleteTexture(texture);
  return error === gl.NO_ERROR || error === gl.CONTEXT_LOST_WEBGL;
}
