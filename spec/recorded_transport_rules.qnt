module recorded_transport_rules {
  import recorded_transport_histories.* from "./recorded_transport_histories"

  type Attempt = { op: str, args: List[str], code: int, stdout: List[List[str]],
    stderr: List[List[str]], source: str, destination: str }
  type Observation = { scenario: int, attempts: List[Attempt] }
  type Ids = str -> str
  type Match = { ids: Ids, valid: bool }

  pure def matchCell(state: Match, cell: Cell, actual: str): Match =
    if (not(state.valid)) state
    else if (cell.kind == "text") { ...state, valid: cell.value == actual }
    else if (cell.kind == "id") { ...state, valid:
      state.ids.keys().contains(cell.value) and state.ids.get(cell.value) == actual }
    else if (cell.kind == "capture" and actual != "" and not(state.ids.keys().contains(cell.value))
      and not(state.ids.keys().exists(alias => state.ids.get(alias) == actual)))
      { ...state, ids: state.ids.put(cell.value, actual) }
    else { ...state, valid: false }

  pure def matchRows(ids: Ids, expected: List[List[Cell]], actual: List[List[str]]): Match = {
    val start = { ids: ids, valid: expected.length() == actual.length() }
    if (not(start.valid)) start
    else range(0, expected.length()).foldl(start, (state, i) => {
      if (expected[i].length() != actual[i].length()) { ...state, valid: false }
      else range(0, expected[i].length()).foldl(state, (row, j) => matchCell(row, expected[i][j], actual[i][j]))
    })
  }
}
