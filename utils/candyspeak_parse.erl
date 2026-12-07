%% The parser: an LR engine for candyspeak.y, the grammar the C compiler
%% parses with too. The tables are candyspeak_parse_tab (lrgen.py, from
%% bison's automaton), the actions candyspeak_parse_act. Takes the tokens
%% candyspeak_scan gives: {ok, AST} or {error, {Line, ?MODULE, Message}}.
-module(candyspeak_parse).
-export([parse/1, parse/2, format_error/1, expand/1]).

%% The program: the tokens expanded first (expand/1), as csp does before
%% its grammar sees a line.
parse(Tokens) ->
    case expand(Tokens) of
	{ok, Ts} -> raw(Ts);
	Error -> Error
    end.

%% The GRAMMAR alone, no expansion: Act(Name, Values) is what each reduction
%% makes of its right hand side (tests/lr holds it against csp's engine).
parse(Tokens, Act) ->
    loop([0], [], Tokens, Act).

raw(Tokens) -> loop([0], [], Tokens, fun candyspeak_parse_act:act/2).

loop(Ss = [S | _], Vs, Ts, Act) ->
    T = case Ts of
	    [T0 | _] -> T0;
	    [] -> {'$end', 999999}
	end,
    case candyspeak_parse_tab:action(S, element(1, T)) of
	{shift, S1} ->
	    loop([S1 | Ss], [T | Vs], tl_or_end(Ts), Act);
	{reduce, R} ->
	    {Nt, N, Name} = candyspeak_parse_tab:rule(R),
	    {Args, Vs1} = take(N, Vs, []),
	    Ss1 = lists:nthtail(N, Ss),
	    V = Act(Name, Args),
	    loop([candyspeak_parse_tab:goto(hd(Ss1), Nt) | Ss1], [V | Vs1], Ts, Act);
	accept ->
	    [_End, Program | _] = Vs,
	    {ok, Program};
	error ->
	    {error, {element(2, T), ?MODULE, ["syntax error before: ", text(T)]}}
    end.

tl_or_end([_ | Ts]) -> Ts;
tl_or_end([]) -> [].

%% the N values on top, in the order the rule has them
take(0, Vs, Acc) -> {Acc, Vs};
take(N, [V | Vs], Acc) -> take(N - 1, Vs, [V | Acc]).

%% the token as written, quoted as the Erlang parsers quote it
text({_, _, V}) -> io_lib:format("~tp", [V]);
text({'$end', _}) -> "end of file";
text({Cat, _}) -> io_lib:write_atom(Cat).

format_error(Message) ->
    case io_lib:deep_char_list(Message) of
	true -> Message;
	_ -> io_lib:write(Message)
    end.

%%% ------------------------------------------------------------ expansion
%%%
%%%   [i=0..5] CLed[i] = (CarReq >> i) & 1          the line, once per i
%%%   #local Up = [| i=0..4 : UBtn[i] << i]          (t0 | t1 | ... | t4)
%%%
%%% What csp does in csp_compile.c (for_line, for_reduce) before its grammar
%%% sees a line, done here on the scanner's tokens: a binder is `name=lo..hi',
%%% more of them nest, a bound may use an earlier name; any other item is a
%%% FILTER, a constant condition. The name is a constant in each copy and must
%%% not be one the program has. A reduction's op is | & ^ + * && ||, its
%%% identity when there are no values. What comes out is ordinary lines, the
%%% source line's number on each.

-define(FOR_MAX, 4).
-define(FOR_COUNT, 256).
-define(MAX_LINE_TOKENS, 240).

expand(Tokens) ->
    try {ok, expand_lines(lines(Tokens, []), #{decls => [], names => [], blocks => []})}
    catch throw:{for_error, L, M} -> {error, {L, ?MODULE, M}}
    end.

%% The tokens line by line, each with its `end of line'.
lines([], []) -> [];
lines([], Acc) -> [lists:reverse(Acc)];
lines([T = {'end of line', _} | Ts], Acc) -> [lists:reverse([T | Acc]) | lines(Ts, [])];
lines([T | Ts], Acc) -> lines(Ts, [T | Acc]).

expand_lines([], _S) -> [];
expand_lines([Line | Ls], S) ->
    Out = case Line of
	      [{'[', _}, {'WORD', _, _}, {'=', _} | _] -> for_line(Line, S);
	      _ -> [checked(reduce(Line, S))]
	  end,
    S1 = lists:foldl(fun note/2, S, Out),
    lists:append(Out) ++ expand_lines(Ls, S1).

%% `[items] statement': the statement once for each combination.
for_line(Line = [{'[', L} | _], S) ->
    {Items, Rest} = close(tl(Line), 0, []),
    case Rest of
	[{'end of line', _}] -> throw({for_error, L, "syntax error before: end of line"});
	_ -> ok
    end,
    [checked(reduce(subst(Rest, E), S)) || E <- walk(items(Items), [], S, L)].

checked(Line = [T | _]) ->
    case length(Line) - 1 > ?MAX_LINE_TOKENS of
	true ->
	    throw({for_error, element(2, T),
		   lists:flatten(io_lib:format("line too complex -- more than ~w tokens; split it",
					       [?MAX_LINE_TOKENS]))});
	false -> Line
    end.

%% The tokens up to the `]' that closes, and what follows it.
close([T = {']', _} | Ts], 0, Acc) -> _ = T, {lists:reverse(Acc), Ts};
close([T = {C, _} | Ts], D, Acc) when C =:= '['; C =:= '(' -> close(Ts, D + 1, [T | Acc]);
close([T = {C, _} | Ts], D, Acc) when C =:= ']'; C =:= ')' -> close(Ts, D - 1, [T | Acc]);
close([T | Ts], D, Acc) -> close(Ts, D, [T | Acc]);
close([], _, Acc) ->
    L = case Acc of [T | _] -> element(2, T); [] -> 0 end,
    throw({for_error, L, "syntax error before: end of line"}).

%% Split at the `,'s outside brackets.
items(Ts) -> split(Ts, 0, [], []).

split([], _, Cur, Acc) -> lists:reverse([lists:reverse(Cur) | Acc]);
split([{',', _} | Ts], 0, Cur, Acc) -> split(Ts, 0, [], [lists:reverse(Cur) | Acc]);
split([T = {C, _} | Ts], D, Cur, Acc) when C =:= '['; C =:= '(' -> split(Ts, D + 1, [T | Cur], Acc);
split([T = {C, _} | Ts], D, Cur, Acc) when C =:= ']'; C =:= ')' -> split(Ts, D - 1, [T | Cur], Acc);
split([T | Ts], D, Cur, Acc) -> split(Ts, D, [T | Cur], Acc).

%% An item's `..' outside brackets: {Lo, Hi} or none.
dotdot(Ts) -> dotdot(Ts, 0, []).
dotdot([], _, _) -> none;
dotdot([{'..', _} | Ts], 0, Acc) -> {lists:reverse(Acc), Ts};
dotdot([T = {C, _} | Ts], D, Acc) when C =:= '['; C =:= '(' -> dotdot(Ts, D + 1, [T | Acc]);
dotdot([T = {C, _} | Ts], D, Acc) when C =:= ']'; C =:= ')' -> dotdot(Ts, D - 1, [T | Acc]);
dotdot([T | Ts], D, Acc) -> dotdot(Ts, D, [T | Acc]).

%% Every combination of the names' values the items allow: a list of
%% [{Name, Value}], the outer names first.
walk(Items, E, S, L) ->
    Es = walk1(Items, E, S, L),
    case length(Es) > ?FOR_COUNT of
	true ->
	    throw({for_error, L, lists:flatten(io_lib:format(
				   "too many items on one line -- max ~w", [?FOR_COUNT]))});
	false -> Es
    end.

walk1([], E, _S, _L) -> [E];
walk1([[{'WORD', L, N}, {'=', _} | R] | Rest], E, S, _) when R =/= [] ->
    case dotdot(R) of
	none -> filter([{'WORD', L, N}, {'=', L} | R], Rest, E, S, L);
	{Lo, Hi} ->
	    case lists:member(N, maps:get(names, S)) orelse lists:keymember(N, 1, E) of
		true ->
		    throw({for_error, L, lists:flatten(io_lib:format(
					   "~s in [~s=..] is already a name -- an expansion needs one of its own",
					   [N, N]))});
		false -> ok
	    end,
	    length(E) >= ?FOR_MAX andalso
		throw({for_error, L, lists:flatten(io_lib:format(
				       "too many items on one line -- max ~w", [?FOR_MAX]))}),
	    [X || V <- lists:seq(const(Lo, E, S, L), const(Hi, E, S, L)),
		  X <- walk1(Rest, E ++ [{N, V}], S, L)]
    end;
walk1([It | Rest], E, S, L) -> filter(It, Rest, E, S, L).

filter(It, Rest, E, S, L) ->
    case const(It, E, S, L) of
	0 -> [];
	_ -> walk1(Rest, E, S, L)
    end.

%% The tokens, the names put in, as a constant integer.
const([], _E, _S, L) -> throw({for_error, L, "syntax error before: .."});
const(Ts = [T | _], E, #{decls := Ds}, _) ->
    L = element(2, T),
    Bad = {for_error, L, "a bound or a filter in [..] is fixed when the program is built -- it must be a constant"},
    case raw([{'WORD', L, "_"}, {'=', L} | subst(Ts, E)] ++ [{'end of line', L}]) of
	{ok, [{rule, _, [{'=', _, _, X}], _}]} ->
	    try candyspeak_eval:eval(X, #{}, candyspeak_eval:env(lists:reverse(Ds))) of
		V when is_integer(V) -> V;
		true -> 1;
		false -> 0;
		_ -> throw(Bad)
	    catch error:_ -> throw(Bad)
	    end;
	_ -> throw(Bad)
    end.

%% A name the expansion has, as its value: not after a `.' (a part, a
%% member) and not before a `(' (a call).
subst(Ts, []) -> Ts;
subst(Ts, E) -> subst(Ts, E, none).

subst([], _E, _Prev) -> [];
subst([T = {'WORD', L, N} | Ts], E, Prev) ->
    Call = case Ts of [{'(', _} | _] -> true; _ -> false end,
    case lists:keyfind(N, 1, lists:reverse(E)) of
	{_, V} when Prev =/= '.', not Call -> int(V, L) ++ subst(Ts, E, 'WORD');
	_ -> [T | subst(Ts, E, 'WORD')]
    end;
subst([T | Ts], E, _Prev) -> [T | subst(Ts, E, element(1, T))].

int(V, L) when V >= 0 -> [{'INT', L, integer_to_list(V)}];
int(V, L) -> [{'(', L}, {'-', L}, {'INT', L, integer_to_list(-V)}, {')', L}].

-define(IS_REDOP(C), (C =:= '|' orelse C =:= '&' orelse C =:= '^' orelse C =:= '+'
		      orelse C =:= '*' orelse C =:= '&&' orelse C =:= '||')).

%% Every `[op items : expr]' written out, the outermost first.
reduce(Ts, S) ->
    case find_red(Ts, []) of
	none -> Ts;
	{Before, [{'[', L}, {Op, _} | After]} ->
	    {Inside, Rest} = close(After, 0, []),
	    {Items, Body} = colon(Inside, L),
	    Terms = [[{'(', L}] ++ subst(Body, E) ++ [{')', L}] || E <- walk(items(Items), [], S, L)],
	    Mid = case Terms of
		      [] -> int(identity(Op), L);
		      _ -> lists:append(lists:join([{Op, L}], Terms))
		  end,
	    reduce(Before ++ [{'(', L}] ++ Mid ++ [{')', L}] ++ Rest, S)
    end.

find_red([], _) -> none;
find_red(Ts = [{'[', _}, {Op, _}, {'WORD', _, _}, {'=', _} | _], Acc) when ?IS_REDOP(Op) ->
    {lists:reverse(Acc), Ts};
find_red([T | Ts], Acc) -> find_red(Ts, [T | Acc]).

identity('&') -> -1;
identity('*') -> 1;
identity('&&') -> 1;
identity(_) -> 0.

%% The items and the body: at the `:' outside brackets.
colon(Ts, L) -> colon(Ts, 0, [], L).
colon([{':', _} | Ts], 0, Acc, _L) when Ts =/= [] -> {lists:reverse(Acc), Ts};
colon([T = {C, _} | Ts], D, Acc, L) when C =:= '['; C =:= '(' -> colon(Ts, D + 1, [T | Acc], L);
colon([T = {C, _} | Ts], D, Acc, L) when C =:= ']'; C =:= ')' -> colon(Ts, D - 1, [T | Acc], L);
colon([T | Ts], D, Acc, L) -> colon(Ts, D, [T | Acc], L);
colon([], _, _, L) -> throw({for_error, L, "syntax error before: ]"}).

%% What a line written out declares: the names the next lines may not take,
%% a #define's and a #constant's value. A module's own names go at its #end.
note(Line, S = #{decls := Ds, names := Ns, blocks := Bs}) ->
    case raw(Line) of
	{ok, [D]} ->
	    S1 = case decl_names(D) of
		     [] -> S;
		     New -> S#{names := New ++ Ns}
		 end,
	    S2 = case element(1, D) of
		     K when K =:= define; K =:= constant -> S1#{decls := [D | Ds]};
		     _ -> S1
		 end,
	    case element(1, D) of
		module -> S2#{blocks := [{module, maps:get(names, S2)} | Bs]};
		K2 when K2 =:= in_states; K2 =:= 'when' -> S2#{blocks := [block | Bs]};
		'end' ->
		    case Bs of
			[{module, Before} | Bs1] -> S2#{blocks := Bs1, names := Before};
			[_ | Bs1] -> S2#{blocks := Bs1};
			[] -> S2
		    end;
		_ -> S2
	    end;
	_ -> S
    end.

decl_names({states, _, Ws}) -> [N || {'WORD', _, N} <- Ws];
decl_names({object, _, _, {'WORD', _, O}, _}) -> [O];
decl_names(D) when element(1, D) =:= define; element(1, D) =:= constant;
		   element(1, D) =:= variable; element(1, D) =:= local;
		   element(1, D) =:= param; element(1, D) =:= timer;
		   element(1, D) =:= digital; element(1, D) =:= analog;
		   element(1, D) =:= field; element(1, D) =:= buffer ->
    case element(3, D) of
	{'WORD', _, N} -> [N];
	_ -> []
    end;
decl_names(_) -> [].
