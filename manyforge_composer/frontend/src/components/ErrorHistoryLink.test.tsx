import { renderToStaticMarkup } from 'react-dom/server';
import { expect, it } from 'vitest';
import { ErrorHistoryLink } from './ErrorHistoryLink';
import { requestOpenHistory, takeOpenHistoryRequest } from '../state/historyNavigation';

it('names the details in History; opening hands the error_reference filter over once', () => {
  expect(renderToStaticMarkup(<ErrorHistoryLink reference="00000000000000ff-12" />)).toContain('details in History');
  requestOpenHistory({ errorReference: '00000000000000ff-12' });
  expect(takeOpenHistoryRequest()).toEqual({ errorReference: '00000000000000ff-12' });
  expect(takeOpenHistoryRequest()).toBeNull();
});
