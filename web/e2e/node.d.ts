// The one Node function the e2e tests import (@types/node is not a dependency, see config.d.ts).
declare module "node:fs" {
  export function readFileSync(path: string, encoding: "utf8"): string;
}
