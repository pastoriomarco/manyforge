import { requestOpenHistory } from '../state/historyNavigation';

/**
 * "details in History" on a structured error that has a reference: opens
 * Runtime / history filtered to the writer's whole record of the error.
 */
export function ErrorHistoryLink({ reference }: { reference: string }) {
  return (
    <button
      type="button"
      className="text-button"
      title={`Open History filtered to error reference ${reference}, the whole error as its writer recorded it.`}
      onClick={() => requestOpenHistory({ errorReference: reference })}
    >details in History</button>
  );
}
