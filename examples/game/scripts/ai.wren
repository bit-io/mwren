import "game" for Player, Log

var hero = Player.new("Ada")
hero.damage(30)
Log.info("%(hero.name) ma %(hero.hp) HP")

var onTurn = Fn.new {|turn|
  hero.damage(turn)
  return hero.hp
}

var story = Fn.new {|name|
  var answer = Fiber.yield("Witaj, %(name). Idziesz dalej?")
  if (answer == "tak") return "Smok czeka."
  return "Wracasz do domu."
}
