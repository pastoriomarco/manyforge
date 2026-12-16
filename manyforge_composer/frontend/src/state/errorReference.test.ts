import { describe, expect, it } from 'vitest';
import { parseTypedError } from '../api/parsers/components';
import { historianListPath } from '../api/client';
import { errorReferenceText } from './errorReference';
import { formatStructuredError, typedErrorDisplay } from './structuredError';

describe('errorReferenceText', () => {
  it('formats the epoch as 16 lowercase hex digits and the sequence as decimal', () => {
    expect(errorReferenceText({ writer_epoch: 255, sequence: 12 })).toBe('00000000000000ff-12');
  });

  it('keeps an epoch beyond 2^53 exact (decimal text on the wire)', () => {
    expect(errorReferenceText({ writer_epoch: '18364758544493064720', sequence: '9007199254740993' }))
      .toBe('fedcba9876543210-9007199254740993');
    expect(errorReferenceText({ writer_epoch: '18446744073709551615', sequence: 1 }))
      .toBe('ffffffffffffffff-1');
  });

  it('gives no key for a missing, zero or malformed reference', () => {
    expect(errorReferenceText(undefined)).toBeNull();
    expect(errorReferenceText({ writer_epoch: 0, sequence: 1 })).toBeNull();
    expect(errorReferenceText({ writer_epoch: 5, sequence: 0 })).toBeNull();
    expect(errorReferenceText({ writer_epoch: '18446744073709551616', sequence: 1 })).toBeNull();
    expect(errorReferenceText({ writer_epoch: '0x10', sequence: 1 })).toBeNull();
  });
});

describe('an error with a reference', () => {
  const wire = { code: 'x', producer: 'p', details: {}, reference: { writer_epoch: '18364758544493064720', sequence: 3 } };

  it('is parsed, shown as a History key and filters History by it', () => {
    const error = parseTypedError(wire, 'error');
    expect(error.reference).toEqual(wire.reference);
    const shown = formatStructuredError(typedErrorDisplay({ ...error, details: {} }, null));
    expect(shown.historyReference).toBe('fedcba9876543210-3');
    expect(historianListPath({ errorReference: shown.historyReference! })).toContain('error_reference=fedcba9876543210-3');
  });

  it('takes the key from the cause when the error has none', () => {
    const { reference, ...bare } = wire;
    const error = parseTypedError({ ...bare, cause: { code: 'c', producer: 'q', reference } }, 'error');
    expect(typedErrorDisplay({ ...error, details: {} }, null).historyReference).toBe('fedcba9876543210-3');
  });

  it('has no link key without a reference', () => {
    const { reference, ...bare } = wire;
    expect(formatStructuredError(typedErrorDisplay({ ...parseTypedError(bare, 'error'), details: {} }, null)).historyReference)
      .toBeUndefined();
  });
});
