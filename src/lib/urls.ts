/**
 * The app is served from the site root unless it was built with an explicit
 * `baseUrl`; only then is there somewhere else to go "home" to. Vite's
 * default (relative `./`) counts as root: the page could be anywhere.
 */
export const BASE_URL = import.meta.env.BASE_URL;
export const SHOW_HOME = BASE_URL !== '/' && BASE_URL !== './';

// The page is served at the base URL without its trailing slash ("/123"; see
// manifestIndexUrl in vite.config.ts), except for the site root and a relative
// build, which stay as they are.
export const MAIN_URL = SHOW_HOME ? BASE_URL.slice(0, -1) : BASE_URL;

/** The page that tracks one process (process.html, a second Vite entry). */
export const PROCESS_URL = `${BASE_URL}process.html`;

/** The page that sums a process and its descendants (tree.html, a third entry). */
export const TREE_URL = `${BASE_URL}tree.html`;
