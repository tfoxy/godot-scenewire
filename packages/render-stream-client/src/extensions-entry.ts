/** Extension-authoring helpers with no DOM or client code, for extensions that run in the
 * receiver worker. The main entry re-exports the same names. */
export {
  type Affine2D,
  type ExtensionFrame,
  type ExtensionSession,
  ITEM_ROW_STRIDE,
  type ItemMeta,
  type ItemMetaBatch,
  type ItemMetaField,
  type ItemMetaGrant,
  type ItemQuery,
  invertAffine,
  mulAffine,
  type OverrideTable,
  type OverrideValues,
  type Point,
  queryEpoch,
  queryItemRows,
  queryVisibleMany,
  type Rect,
  type RenderStreamExtension,
  type RGBA,
} from "./extensions";
