// @scenewire/render-stream-client: a live render-stream client.
// Private until the wire freezes; consumers alias this source.

export {
  createRenderStreamClient,
  type GamePoint,
  type LowLatencyContextRequest,
  type RenderStreamClient,
  type RenderStreamClientOptions,
} from "./client";
export type { ColdPayload } from "./cold";
export type {
  RenderStreamBackingInfo,
  RenderStreamCoverStats,
  RenderStreamDamageLimits,
  RenderStreamResidency,
  StaticCacheStats,
} from "./core";
export {
  type RenderStreamEndpoint,
  RenderStreamEndpointError,
  type RenderStreamProtocol,
  validateEndpoint,
} from "./endpoint";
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
export {
  FRAME_CAP_QUIET_MS,
  IDLE_ANIMATION_COLOR_STEP_MAX,
  IDLE_ANIMATION_MAX_PX,
  IDLE_COLOR_STEP_MAX,
  IDLE_MOTION_MAX_PX,
  type RenderStreamFrameCap,
  type RenderStreamFrameCapBounds,
} from "./frame-cap";
export { type ClientHelloFacts, clientHello } from "./hello";
export type {
  HintEntry,
  HintLead,
  HintState,
  ResourceHintRecord,
  ResourceHintVariant,
} from "./hints";
export { type CoreBuild, CoreLoadError, type RenderStreamCore } from "./loader";
export {
  type ApplyOn,
  type CreditStage,
  type InputPresentedCallback,
  RECONNECT_BACKOFF_MS,
  RESOURCE_LOG_MAX,
  type RenderStreamFailureReason,
  type RenderStreamStats,
  type RenderStreamStatus,
  type RenderStreamTapEcho,
  type ResourceDiagnostic,
  type ResourceDiagnostics,
  type ResourceUnavailableReason,
  RS_CLOSE_PRESENTATION,
  RS_CLOSE_PRESENTATION_REASON,
} from "./loop";
export {
  type MovementBounds,
  type MovementEvidence,
  type MovementHit,
  type MovementPicture,
  type MovementPose,
  MovementReceiver,
  type MovementRoot,
  type MovementRow,
} from "./movement";
export type { RenderStreamPacing } from "./pacing";
export {
  type PointerTargetResolverOptions,
  pointerTargetIdentity,
  pointerTargetResolver,
  type RenderStreamPointerTarget,
  type RenderStreamPointerTargetResolver,
} from "./pointer-targets";
export {
  createRecorder,
  type RecorderOptions,
  type Recording,
  type RecordKind,
  type RenderStreamRecorder,
} from "./recorder";
export { ResourceMemory } from "./resource-memory";
export {
  computeSpreadItem,
  containerHAlignFactor,
  createSpreadExtension,
  fieldDx,
  rootSpreadContext,
  type SpreadBudget,
  type SpreadContext,
  type SpreadDeps,
  type SpreadOptions,
  type SpreadOut,
  type SpreadShape,
  spreadDelta,
} from "./spread";
export type { TextureTranscoderOptions } from "./texture-transcoder";
export {
  isAndroidPage,
  type RenderStreamCarrier,
  type RenderStreamTransport,
  type RenderStreamTransportEvents,
  type RenderStreamTransportFactory,
  webSocketTransport,
  webTransportAvailable,
} from "./transport";
