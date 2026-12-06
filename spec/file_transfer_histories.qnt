module file_transfer_histories {
  import transfer_histories as h from "./transfer_histories"
  pure val requests = h::seedBoth.concat(List(
    h::stage(h::minimal, "incoming", "staged"),
    h::stage(h::minimal, "incoming", "occupied"),
    h::publish(h::alternative, "incoming", "oldHead", "advanced"),
    h::publish(h::alternative, "incoming", "oldHead", "stale"),
    h::publish(h::alternative, "incoming", "root", "same"),
    h::publish(h::minimal, "incoming", "root", "rewind"),
    h::receive(h::alternative, "origin", "main", "none", "tracked"),
    h::receive(h::minimal, "origin", "main", "root", "tracked-old"),
    h::receive(h::alternative, "origin", "main", "root", "tracked-stale")
  )).concat(h::integrity("dest")).concat(h::finish)
  var histories: List[List[h::Request]]
  action init = histories' = List(requests)
  action step = histories' = histories
}
