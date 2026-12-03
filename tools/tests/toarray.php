<?php


function test(): array {

  return new class { public function __toArray() { return [1,2,3];}};
}

var_dump(test()); 


?>