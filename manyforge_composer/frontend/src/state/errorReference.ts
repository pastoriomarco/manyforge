/**
 * A typed error's reference (OD-547): the writer's epoch and the error's
 * sequence in it. History holds the error whole under the key
 * `<16 lowercase hex epoch>-<decimal sequence>` (`error_reference` filter).
 */
export interface ErrorReference {
  /** A JSON number up to 2^53 - 1, decimal text beyond (the link JSON writer's integer rule). */
  writer_epoch: number | string;
  sequence: number | string;
}

const U64_MAX = 18_446_744_073_709_551_615n;

/** A wire integer as a BigInt: a safe integer number or canonical decimal text; null otherwise. */
function wireU64(value: unknown): bigint | null {
  if (typeof value === 'number') return Number.isSafeInteger(value) && value >= 0 ? BigInt(value) : null;
  if (typeof value !== 'string' || !/^(0|[1-9]\d*)$/.test(value)) return null;
  const parsed = BigInt(value);
  return parsed <= U64_MAX ? parsed : null;
}

/** The History key of a reference, without precision loss; null for no or an unusable reference. */
export function errorReferenceText(reference: ErrorReference | undefined | null): string | null {
  if (reference === undefined || reference === null) return null;
  const epoch = wireU64(reference.writer_epoch);
  const sequence = wireU64(reference.sequence);
  if (epoch === null || sequence === null || epoch === 0n || sequence === 0n) return null;
  return `${epoch.toString(16).padStart(16, '0')}-${sequence.toString(10)}`;
}
