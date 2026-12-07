import { execFile } from 'node:child_process';
import { DESKTOP_TOOL, formatDesktopResult, validate } from './desktop.js';

const operations = DESKTOP_TOOL.description.split('\n\n').slice(1).join('\n\n');
export const WAYLAND_DESKTOP_TOOL = {
  ...DESKTOP_TOOL,
  description: 'View and control a Virland guest Wayland window. Use getWindows to discover window IDs, ' +
    'then pass windowId to select an attached or detached window. The default is the focused guest window. ' +
    'Screen sizes, screenshots, and pointer coordinates are relative to the selected window. ' +
    'Screenshots include the guest pointer.\n\n' + operations.replace(
      'Coordinates are screen pixels from the top left corner. The screen is resized when a viewer resizes their window, ' +
      'so read `screen` from a result (or take a screenshot) before aiming at coordinates. ',
      'Read the selected window size or take a screenshot before aiming at coordinates. ',
    ),
  inputSchema: {
    ...DESKTOP_TOOL.inputSchema,
    properties: {
      ...DESKTOP_TOOL.inputSchema.properties,
      windowId: { type: 'string', description: 'A guest window ID from getWindows.' },
    },
  },
};

export async function runWaylandDesktop(args) {
  const errorResult = text => ({ content: [{ type: 'text', text }], isError: true });
  const wrong = validate(args);
  if (wrong) return errorResult(wrong);
  if (args.windowId !== undefined && (typeof args.windowId !== 'string' || !args.windowId)) {
    return errorResult('windowId must be a guest window ID');
  }
  try {
    const output = await new Promise((resolve, reject) => {
      const child = execFile('/usr/bin/kwbox', ['vsock', 'connect', '1025', '2'], {
        timeout: 125_000, maxBuffer: 48 * 1024 * 1024,
      }, (error, stdout) => {
        if (error) reject(new Error('The Virland compositor connection closed or timed out'));
        else resolve(stdout);
      });
      child.stdin.on('error', () => {});
      child.stdin.end(JSON.stringify(args) + '\n');
    });
    const reply = JSON.parse(output);
    return reply.error ? errorResult(reply.error) : formatDesktopResult(reply);
  } catch (error) {
    return errorResult(error.message);
  }
}
