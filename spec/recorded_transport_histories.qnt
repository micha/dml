module recorded_transport_histories {
  type Request = { op: str, args: List[str] }
  type Cell = { kind: str, value: str }
  type Step = { call: Request, label: str, code: int, diagnostic: List[str],
    output: List[List[Cell]], source: str, destination: str }

  pure def text(value: str): Cell = { kind: "text", value: value }
  pure def id(value: str): Cell = { kind: "id", value: value }
  pure def capture(value: str): Cell = { kind: "capture", value: value }
  pure def request(op: str, args: List[str]): Step = {
    call: { op: op, args: args }, label: "ok", code: 0, diagnostic: List(), output: List(),
    source: "unobserved", destination: "unobserved"
  }
  pure def seed(role: str, ref: str, alias: str, value: str, parents: List[str]): Step = {
    ...request("seed", List(role, ref, alias, value).concat(parents)), output: List(List(capture(alias)))
  }
  pure def receive(label: str, stepDef: Step, alias: str, destination: str): Step = {
    ...stepDef, label: label, output: List(List(id(alias))), destination: destination
  }
}
