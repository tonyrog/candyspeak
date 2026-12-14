%%% @author Claude Opus 5
%%% @doc
%%%     candyspeak -> varp `system', for bounded model checking. What a user
%%%     writes, every #annotate varp, is described in doc/varp.md.
%%%
%%%     Reads the same parse tree candyspeak.erl:to_c/1 walks, and emits a varp
%%%     model of the program, so a property can be PROVED rather than tested.
%%%
%%%         candyspeak_varp:file("demo/home.csp").      %% -> demo/home.varp
%%%         candyspeak_varp:file(In, Out).
%%%
%%%     THE TRANSLATION
%%%
%%%     candyspeak rules read the COMMITTED state, which is what varp's
%%%     synchronous composition already does: a condition reads `X' (the value at
%%%     step i-1) and an assignment writes `next(X)'. Sensors become `input',
%%%     which is a free choice per step, matching a DIN committed at the top of
%%%     the cycle. One cycle is one `next'.
%%%
%%%     Several rules may write the same variable AND THE LAST ONE WINS. That
%%%     becomes a priority chain: the guard of a later rule is negated in every
%%%     earlier branch, and a final branch holds the value when nothing matched.
%%%     The chain must be TOTAL -- a variable left undetermined in some case is
%%%     not "unchanged", it is anything the solver likes.
%%%
%%%     A #local with a formula is inlined where it is read: it is computed from
%%%     the committed state in the same cycle, which is exactly what a guard
%%%     reads. An input #buffer is free bytes `B_b0'.. and a free `B_rx'; the
%%%     bytes may change in any step, more than a bus can do. A #param is set
%%%     after delivery, so it is FROZEN, not fixed: a state with a free initial
%%%     value that never changes, and a proof holds for every setting at once.
%%%     `translate(In, [{params, fixed}])' makes them the declared numbers.
%%%
%%%     STORES WRAP. varp arithmetic is exact and `==' compares values, so
%%%     `next(N) == N + 1' on an 8 bit N has NO successor at 255 -- a path the
%%%     program takes would be cut off, and a proof would skip it. Every value
%%%     stored into a variable or a local is therefore folded into the declared
%%%     width with varp's wrap(E, T), the low bits read as the target's type,
%%%     when the interval of what the expression can be (rng/2) leaves it.
%%%     Arithmetic between the stores is exact, where the runtime is 32 bit.
%%%
%%%     WHAT CANNOT BE MODELLED, and what is done about it
%%%
%%%     TIME. A timer is two state variables, u_run_T and u_el_T (ms since it
%%%     started, its period when it is not running), and one input u_dt, the ms
%%%     that pass before the step -- the same for every timer, any amount. The
%%%     input sweep comes first in a cycle, so a timer whose u_el_T + u_dt has
%%%     reached its period has fired and is off when the rules read it; a write
%%%     is a request the output sweep acts on, `T = 1' starting it over from
%%%     zero and `T = 0' stopping it. Declared `= 1' it runs from the setup,
%%%     before INIT. The period must be a number: a literal, a #define, a
%%%     #param taken at its value.
%%%
%%%     OBJECTS are flattened before anything else (expand/1): every member
%%%     once per instance as `s1.X', its own State, the instance line's
%%%     bindings as the runtime makes them.
%%%
%%%     Part writes other than `T.period = X' (see timers/1), an array at an
%%%     index only the run knows (scalar/2), `/', a shift by a variable that
%%%     can be more than 32 amounts or of a value that may be negative, and
%%%     the arithmetic functions are not translated. A variable written by any such rule is emitted as `input'
%%%     instead of `state': FREE. That is deliberately conservative -- the model
%%%     then has MORE behaviour than the program, so a proof still holds, while a
%%%     counterexample may be spurious and has to be read against the source.
%%%     The alternative, dropping the rule, would make the model have LESS
%%%     behaviour, and then a proof would mean nothing.
%%%
%%%     PROPERTIES come from the source, written in candyspeak:
%%%
%%%         #annotate varp invariant "(Red+Yellow+Green) <= 1"
%%%         #annotate varp assume "!(ErrTemp && IsOn)"
%%%         #annotate varp reach "Out && InDis"
%%%
%%%     The string is parsed by candyspeak's own parser and translated as a
%%%     guard is, so it reads the committed state with the program's names.
%%%
%%%     A REACH is a question about ONE CYCLE, the one that would see it --
%%%     what the panel's goal asks. In it a name is what that cycle reads: a
%%%     state the value before the cycle, an input its sample in the cycle.
%%%     X' (or after(X)) is what the cycle leaves X at, and rising(I),
%%%     falling(I) are between the last sample and this one:
%%%
%%%         State == Night && HallMotion && !HallLight'
%%%
%%%     -- motion at night, and the cycle does not light the hall. In varp a
%%%     cycle is the step t-1 -> t (an input in `next' is the step after's),
%%%     so the model keeps a shadow u_p_X of every state the question reads,
%%%     next(u_p_X) == X, and u_q_I of an input's last sample; u_seen says a
%%%     cycle has run at all. A reach found at step t is reached in cycle t.
%%%     One form is varp's own, a COUNT over conditions, as the whole string:
%%%
%%%         #annotate varp assume "[LTE 1](!K1, !K2, !K3, !K4)"
%%%
%%%     -- at most one key of a keypad down at a time, each argument a
%%%     candyspeak condition (see prop_expr/4).
%%%
%%%     INPUTS says how a set of inputs can move, as the hardware behind them
%%%     lets them -- a keypad that reports one key, pressed or let go, at a
%%%     time:
%%%
%%%         #annotate varp inputs "K1 K2 K3 K4 : low, down <= 1, events <= 1"
%%%
%%%     The names, then what is counted over them in every cycle: `down' the
%%%     ones held, `events' the ones pressed or let go since the last sample,
%%%     `presses' and `releases' each alone; <= < == >= > and a number.
%%%     `low': held is 0 (active low), so a press is a falling edge; `high',
%%%     the default, says the other. Each count
%%%     is a [LTE n](...) assumed in every cycle, as the solver's own are, so
%%%     the edges are allowed.
%%%     Every invariant is conjoined with `St != FAILSAFE' into the one
%%%     invariant item, which is varp's default property; one reach and one
%%%     eventually at most, picked with `--property <system>_reach'. A name
%%%     the model does not have is an error, not a free guess: a property
%%%     over a guess proves nothing.
%%% @end

-module(candyspeak_varp).

-export([file/1, file/2]).
-export([translate/1, translate/2]).
-export([model/2, bmc/3, bmc/4, prove/5, prove/6, trace/1, varp_cmd/0]).
-export([collect/1, collect/2, check/2]).         % for tests

-define(FAILSAFE, 2).
-define(FIRST_USER_STATE, 3).          % INIT 0, NORMAL 1, FAILSAFE 2
-define(IS_CMP(Op), (Op =:= '==' orelse Op =:= '!=' orelse Op =:= '<' orelse
		     Op =:= '<=' orelse Op =:= '>' orelse Op =:= '>=')).
-define(IS_LOGIC(Op), (Op =:= '&&' orelse Op =:= '||')).
-define(IS_BITS(Op), (Op =:= '&' orelse Op =:= '|' orelse Op =:= '^')).
-define(U32, 4294967296).
-define(IS_DECL(K), (K =:= variable orelse K =:= digital orelse K =:= analog
		     orelse K =:= timer orelse K =:= local orelse K =:= buffer
		     orelse K =:= param orelse K =:= constant orelse
		     K =:= define)).

%%% ------------------------------------------------------------------ entry

file(In) ->
    Out = filename:rootname(In) ++ ".varp",
    file(In, Out).

file(In, Out) ->
    case translate(In) of
	{ok, IoList} ->
	    case file:write_file(Out, IoList) of
		ok    -> {ok, Out};
		Error -> Error
	    end;
	Error -> Error
    end.

translate(In) -> translate(In, []).

%% The whole program, #import included: candyspeak:parse/2 expands the imports
%% (the same rules as csp), and `sources' marks where each file starts, so a
%% rule from an imported file is shown as file:line and not as a line number
%% that means something else in the file being translated.
translate(In, Opts) ->
    case model(In, Opts) of
	{ok, #{text := Text}} -> {ok, Text};
	Error                 -> Error
    end.

%% The text, and what a tool asking varp questions needs to read the answer:
%% the system's name, and what the model leaves free -- the inputs, the
%% variables written by rules it cannot model, the frozen #params, and the
%% guards abstracted to a free choice ({Name, Line}).
%%
%% `{reach, "candyspeak expr"}' in Opts is the question: it replaces any
%% `#annotate varp reach' in the source.
model(In, Opts) ->
    case parse_world(In, proplists:get_value(sim, Opts)) of
	{ok, Ast00} ->
	    Arrs = arrays_of(Ast00),
	    Ast0 = scalar(Ast00, Arrs),
	    case try {ok, expand(Ast0)} catch throw:E0 -> E0 end of
		{ok, Ast} ->
		    try collect(Ast, In, [{arrays, Arrs} | Opts]) of
			C ->
			    {ok, #{text => emit(In, C, Opts),
				   name => system_name(In),
				   inputs => inputs(C),
				   free => maps:get(free, C),
				   frozen => frozen(C),
				   types => maps:map(fun(_, #{width := W,
							      signed := Sg}) ->
							     {W, Sg}
						     end, maps:get(sigs, C)),
				   abstract => maps:get(abstract, C, []),
				   skipped => length(maps:get(skipped, C)),
				   states => number_states(C),
				   timers => [{T, P} || {T, P, _}
							    <- maps:get(timers, C)],
				   frames => frames(Ast, C),
				   names => names(C),
				   hidden => hidden(C),
				   sim => proplists:get_value(sim, Opts)}}
		    catch throw:{varp_annotate, _, _, _} = E -> {error, E}
		    end;
		{instances_not_modelled, _} = E -> {error, E}
	    end;
	Error -> Error
    end.

%%% THE WORLD. `{sim, File}': the simulation csp --sim runs beside the
%%% program is the model of what is around it. Its rules run in every state,
%%% in the same cycle as the program's, so they are rules like any other: an
%%% input of the program a rule of the simulation writes is a state that
%%% follows it, no longer free, and what the simulation reads of the program
%%% are the program's values. What the simulation does not write stays free,
%%% and its own inputs (a door someone blocks) are free too -- the world as
%%% uncertain as it was written. A proof then holds IN THAT WORLD: the
%%% simulation is an assumption, and the header says so.
parse_world(In, undefined) -> candyspeak:parse(In, [sources]);
parse_world(In, Sim) ->
    case {candyspeak:parse(In, [sources]), candyspeak:parse(Sim, [sources])} of
	{{ok, P}, {ok, S}} ->
	    Mine = [N || X <- P, ?IS_DECL(element(1, X)),
			 {'WORD', _, N} <- [element(3, X)]],
	    case [N || X <- S, ?IS_DECL(element(1, X)),
		       {'WORD', _, N} <- [element(3, X)], lists:member(N, Mine)] of
		%% in every state, as csp runs them: not a loose rule of the program
		[] -> {ok, P ++ [{source, 0, Sim}, {in, 0, always}] ++ S ++ [{'end', 0}]};
		Both -> {error, {sim_declares, Both}}
	    end;
	{{ok, _}, Error} -> Error;
	{Error, _} -> Error
    end.

%% The names varp writes that are not the program's: `s1_Seen' for s1.Seen.
%% A trace's columns are read back with it.
names(C) ->
    maps:from_list([{varp_name(N), N}
		    || N <- maps:keys(maps:get(sigs, C)) ++
			   [I ++ ".State" || I <- maps:get(insts, C)],
		       varp_name(N) =/= N] ++
		   [{fname(K, X, M), X ++ "." ++ M ++ Sfx}
		    || {X, Ms} <- maps:get(fmodes, C, []), {M, _} <- Ms,
		       {K, Sfx} <- [{"fa", ".allowed"}, {"ff", ""}]] ++
		   [{tname(K, T), "u_" ++ K ++ "_" ++ T}
		    || {T, _, _} <- maps:get(timers, C), K <- ["run", "el", "per"],
		       varp_name(T) =/= T]).

%%% ------------------------------------------------------------- floats
%%%
%%% FLOATS are Q16.16, as the fixpoint build has them: a `32/fixpoint' state,
%%% the raw int32 scaled by 2^16. varp computes them on the raw integers as
%%% the runtime does -- `*' the product's floor, `/' (a << 16) / b toward
%%% zero, by zero 0 (fix_div) -- and a literal is the very Q16.16 the
%%% runtime gets (IEEE bits correctly rounded, then to the nearest, halves
%%% away from zero). An integer meeting a float is shifted up (CVTIF), and
%%% one that does not fit in 16 bits wraps as CVTIF does, see fx/2.
%%%
%%% frng/2 is the raw interval. `+' and `-' are modular, so their result may
%%% leave int32 and is folded only at the store. What is not modular -- `*',
%%% `/', a comparison, a function, trunc(), round() -- reads what the runtime
%%% has there, the int32 it wrapped to: fop/2 wraps an operand that may not
%%% fit, and fclamp/1 says what is left of its interval.
-define(I32_LO, -2147483648).
-define(I32_HI, 2147483647).

is_flt({'FLT', _, _}, _C) -> true;
is_flt({cval, _, F}, _C) -> F;
is_flt({field, _, {'WORD', _, N}}, C) ->
    case maps:find(N, maps:get(sigs, C)) of
	{ok, #{float := true}} -> true;
	{ok, _} -> false;
	error ->
	    maps:is_key(N, maps:get(fconsts, C, #{})) orelse
		maps:get(float, maps:get(N, maps:get(locals, C), #{}), false)
    end;
is_flt({'-', _, M}, C) -> is_flt(M, C);
is_flt({Op, _, L, R}, C) when Op =:= '+'; Op =:= '-'; Op =:= '*'; Op =:= '/';
			      Op =:= '%' ->
    is_flt(L, C) orelse is_flt(R, C);
is_flt({call, _, {'WORD', _, "after"}, [E]}, C) -> is_flt(E, C);
is_flt({call, _, {'WORD', _, F}, As}, C) when F =:= "min"; F =:= "max";
					       F =:= "abs"; F =:= "clip" ->
    lists:any(fun(A) -> is_flt(A, C) end, As);
is_flt(_, _C) -> false.

%% min, max, abs and clip, of integers or of Q16.16 -- the same ternaries,
%% as the runtime has them (fn_min, fn_clip, ...): a float anywhere makes
%% the call float, and the others are promoted. The interval is a superset.
nfun_rng("min", [{A, B}, {X, Y}]) -> {min(A, X), min(B, Y)};
nfun_rng("max", [{A, B}, {X, Y}]) -> {max(A, X), max(B, Y)};
nfun_rng("abs", [{A, B}]) when A >= 0 -> {A, B};
nfun_rng("abs", [{A, B}]) when B =< 0 -> {-B, -A};
nfun_rng("abs", [{A, B}]) -> {0, max(-A, B)};
nfun_rng("clip", [{A, B}, {L0, L1}, {H0, H1}]) ->
    {lists:min([A, L0, H0]), lists:max([B, L1, H1])};
nfun_rng(_, _) -> error.

nfun_text("min", [A, B]) -> ["((", A, ") < (", B, ") ? (", A, ") : (", B, "))"];
nfun_text("max", [A, B]) -> ["((", A, ") > (", B, ") ? (", A, ") : (", B, "))"];
nfun_text("abs", [X]) -> ["((", X, ") < 0 ? 0 - (", X, ") : (", X, "))"];
nfun_text("clip", [X, L, H]) ->
    ["((", X, ") < (", L, ") ? (", L, ") : ((", X, ") > (", H, ") ? (", H,
     ") : (", X, ")))"].

nfun_arity("min") -> 2;
nfun_arity("max") -> 2;
nfun_arity("abs") -> 1;
nfun_arity("clip") -> 3;
nfun_arity(_) -> none.

fits32({Lo, Hi}) -> Lo >= ?I32_LO andalso Hi =< ?I32_HI.

%% An operand of a Q16.16 operation: an integer is CVTIF'd, its value shifted
%% up sixteen bits in an int32. One that does not fit in 16 bits wraps there,
%% as varp's wrap(I, 32/fixpoint) does: it shifts first and keeps 32 bits.
fx(E, C) ->
    T = vexpr(E, C, num),
    case is_flt(E, C) of
	true -> T;
	false ->
	    case rng(E, C) of
		{ok, {Lo, Hi}} when Lo >= -32768, Hi =< 32767 -> T;
		_ -> ["wrap(", T, ", 32/fixpoint)"]
	    end
    end.

%% An operand as the runtime reads it: wrapped into Q16.16 when it may not
%% fit, and the interval that is left.
fclamp(R) ->
    case fits32(R) of
	true -> R;
	false -> {?I32_LO, ?I32_HI}
    end.

fop(E, C) ->
    T = fx(E, C),
    case frng(E, C) of
	{ok, R} ->
	    case fits32(R) of
		true -> T;
		false -> ["wrap(", T, ", 32/fixpoint)"]
	    end;
	error -> T
    end.

%% The raw Q16.16 interval of a float expression -- or of an integer one,
%% as CVTIF makes it.
frng(E, C) ->
    case is_flt(E, C) of
	false ->
	    case rng(E, C) of
		{ok, {Lo, Hi}} when Lo >= -32768, Hi =< 32767 ->
		    {ok, {Lo * 65536, Hi * 65536}};
		{ok, _} -> {ok, {?I32_LO, ?I32_HI}};      % CVTIF wraps, see fx/2
		error -> error
	    end;
	true -> frng0(E, C)
    end.

frng0({cval, Q, true}, _C) -> {ok, {Q, Q}};
frng0(E = {'FLT', _, _}, _C) ->
    case flit(E) of
	{ok, Q} -> {ok, {Q, Q}};
	error -> error
    end;
frng0({field, _, {'WORD', _, N}}, C) ->
    case maps:find(N, maps:get(fconsts, C, #{})) of
	{ok, Q} -> {ok, {Q, Q}};
	error when is_map_key(N, map_get(cvals, C)), is_map_key(N, map_get(sigs, C)) ->
	    Vs = cvals_of(N, C),
	    {ok, {hd(Vs), lists:last(Vs)}};
	error ->
	    case maps:find(N, maps:get(locals, C)) of
		{ok, L} -> flocal_rng(N, L, C);
		error -> {ok, {?I32_LO, ?I32_HI}}
	    end
    end;
frng0({'-', _, M}, C) ->
    case frng(M, C) of
	{ok, {Lo, Hi}} -> {ok, {-Hi, -Lo}};
	error -> error
    end;
frng0({'+', _, L, R}, C) ->
    fboth(L, R, C, false, fun({A, B}, {X, Y}) -> {A + X, B + Y} end);
frng0({'-', _, L, R}, C) ->
    fboth(L, R, C, false, fun({A, B}, {X, Y}) -> {A - Y, B - X} end);
frng0({'*', _, L, R}, C) ->
    fboth(L, R, C, true,
	  fun({A, B}, {X, Y}) ->
		  Ps = [floor_div(P * Q, 65536) || P <- [A, B], Q <- [X, Y]],
		  {lists:min(Ps), lists:max(Ps)}
	  end);
frng0({'/', _, L, R}, C) ->
    case fboth(L, R, C, true,
	       fun({A, B}, {X, Y}) ->
		       Top = max(abs(A), abs(B)) * 65536,
		       Least = case X =< 0 andalso Y >= 0 of
				   true -> 1;
				   false -> min(abs(X), abs(Y))
			       end,
		       M = Top div Least,
		       {-M, M}
	       end) of
	{ok, R1} -> {ok, R1};                  % wrapped as fix_div casts, vnum/2
	error -> error
    end;
frng0({call, _, {'WORD', _, "after"}, [E]}, C) -> frng(E, C);
frng0({call, _, {'WORD', _, F}, As}, C) ->
    case nfun_arity(F) =:= length(As) of
	true ->
	    Rs = [frng(A, C) || A <- As],
	    case lists:member(error, Rs) of
		false -> {ok, nfun_rng(F, [fclamp(R) || {ok, R} <- Rs])};
		true -> error
	    end;
	false -> error
    end;
frng0(_, _C) -> error.

%% Both operands' intervals, wrapped into int32 when the operation is not
%% modular (see fop/2).
fboth(L, R, C, Strict, F) ->
    case {frng(L, C), frng(R, C)} of
	{{ok, A}, {ok, B}} when Strict -> {ok, F(fclamp(A), fclamp(B))};
	{{ok, A}, {ok, B}} -> {ok, F(A, B)};
	_ -> error
    end.

%% A float #local reads as what was stored, as local_rng/2 for an integer.
flocal_rng(N, L, C) ->
    Seen = maps:get(seen, C, []),
    case lists:member(N, Seen) of
	true -> error;
	false ->
	    case frng(maps:get(expr, L), C#{seen => [N | Seen]}) of
		{ok, R} ->
		    {ok, fclamp(R)};                 % stored, so wrapped
		error -> error
	    end
    end.

floor_div(A, B) when B > 0 ->
    case A rem B of
	0 -> A div B;
	_ when A < 0 -> A div B - 1;
	_ -> A div B
    end.

%% A float literal as the Q16.16 the runtime gets: IEEE bits, correctly
%% rounded (csp_cc's own conversion), then to Q16.16.
flit({'-', _, X}) ->
    case flit(X) of
	{ok, Q} -> {ok, -Q};
	error -> error
    end;
flit({'FLT', _, "-" ++ S}) ->
    case flit({'FLT', 0, S}) of
	{ok, Q} -> {ok, -Q};
	error -> error
    end;
flit({'FLT', _, S}) ->
    try {ok, csp_cc:t(fix_from_ieee, [csp_cc:t(fltbits, [S])])}
    catch _:_ -> error
    end;
flit(_) -> error.

%% Q16.16 raw as an exact decimal: k / 2^16 = k * 5^16 / 10^16.
fdec(Q) ->
    Sign = case Q < 0 of true -> "-"; false -> "" end,
    A = abs(Q),
    I = integer_to_list(A bsr 16),
    F0 = integer_to_list((A band 16#ffff) * 152587890625),   % 5^16
    F1 = lists:duplicate(16 - length(F0), $0) ++ F0,
    F = case string:trim(F1, trailing, "0") of
	    "" -> "0";
	    T -> T
	end,
    Sign ++ I ++ "." ++ F.

init_text(#{float := true, init := Q}) -> fdec(Q);
init_text(#{init := V}) -> integer_to_list(V).

%%% ------------------------------------------------------------- faults
%%%
%%% FAULTS. `#annotate varp X stuck0=true delay=3' gives the input X fault
%%% modes. The world then has X.true, the value the sensor should give -- an
%%% input of its own, which `#annotate varp inputs' constrains and a property
%%% may name -- and X is what the program reads: X.true unless a fault is
%%% active. Per mode two bits: ALLOWED, frozen for the run (u_fa_X_m), and
%%% ACTIVE (u_ff_X_m), which may only be on when allowed, may come in any
%%% step and then stays (noise: chosen again every step). At most `faults
%%% max=K' (default 1) are allowed. Allowed rather than active is what makes
%%% "the property can break with these allowed" monotone in the set.
%%%
%%%   stuck0, stuck1     digital: reads 0, 1           stuck=V   reads V
%%%   frozen             what it read the step before the fault, from then on
%%%   invert             digital: !X.true
%%%   offset=D           X.true + D, inside the input's range
%%%   drift=R            X.true + an offset moving at most R a step from 0
%%%   noise              anything, every step
%%%   delay=N            X.true N steps late
%%%   min=A max=B        no fault: the range of X.true
%%%
%%% When several are active the first in this order wins: noise, stuck0,
%%% stuck1, stuck, frozen; then drift, offset, invert, delay apply to
%%% X.true in turn, delay first.
-define(FAULT_ORDER, ["noise", "stuck0", "stuck1", "stuck", "frozen",
		      "drift", "offset", "invert", "delay"]).

kv_value(true)                 -> true;         % a bare key: `noise'
kv_value({'WORD', _, "true"})  -> true;
kv_value({'WORD', _, "false"}) -> false;
kv_value({'INT', _, S}) ->
    case num_of(S) of
	{ok, V} -> V;
	none -> {bad, S}
    end;
kv_value({'-', _, {'INT', _, S}}) ->
    case num_of(S) of
	{ok, V} -> -V;
	none -> {bad, S}
    end;
kv_value(V) -> {bad, V}.

fname(K, X, M) -> varp_name("u_" ++ K ++ "_" ++ X ++ "_" ++ M).

%% `#annotate varp X hidden' (or hidden=1): X is not shown in a trace.
hidden(C) ->
    [X || {X, Ms, _} <- maps:get(faults, C),
	  lists:member(proplists:get_value("hidden", Ms, false), [true, 1])].

%% The fault annotations checked, X.true made a signal, and every
%% property's X.true read as it: `fmodes' [{X, [{Mode, Value}]}] in the
%% order the modes nest, `franges' [{X, Min, Max}].
faults(C = #{faults := []}) -> C#{fmodes => [], franges => []};
faults(C0) ->
    Sigs = maps:get(sigs, C0),
    %% An input the world writes (a simulation, `{sim, File}') may have
    %% faults: the simulation writes X.true and reads it, the program reads X
    %% through the faults -- the sensor between the world and the program.
    Sim = maps:get(sim, C0),
    InWorld = fun(X) ->
		      Ws = [F || #{target := T, file := F} <- maps:get(rules, C0), T =:= X],
		      Ws =/= [] andalso lists:all(fun(F) -> F =:= Sim end, Ws)
	      end,
    ByWorld = [X || {X, Ms, _} <- merge_faults(maps:get(faults, C0)),
		    [M || {M, _} <- Ms, M =/= "hidden", M =/= "min", M =/= "max"] =/= [],
		    InWorld(X)],
    C = world_writes(ByWorld, C0),
    Written = [T || #{target := T} <- maps:get(rules, C), is_list(T)],
    Edges = lists:usort([N || #{guard := G, expr := E} <- maps:get(rules, C),
			      N <- edge_args(G) ++ edge_args(E)]),
    %% One signal's modes may be on several lines, one to switch off without
    %% the others: they are one signal's, in one assumption.
    Fs = [fault_modes(X, Ms, Loc, Sigs, Written, Edges)
	  || {X, Ms, Loc} <- merge_faults(maps:get(faults, C))],
    Mode = [{X, Md} || {X, Md, _} <- Fs, Md =/= []],
    True = fun(X) -> X ++ ".true" end,
    Faulted = [X || {X, _} <- Mode],
    Sigs1 = maps:merge(Sigs, maps:from_list([{True(X), maps:get(X, Sigs)}
					     || X <- Faulted])),
    Order = lists:append([[N | [True(N) || lists:member(N, Faulted)]]
			  || N <- maps:get(order, C)]),
    Props = [P#{expr := world(E, Faulted, maps:get(world, P, false))}
	     || P = #{expr := E} <- maps:get(props, C)],
    C#{sigs := Sigs1, order := Order, props := Props, fmodes => Mode,
       franges => [{X, R} || {X, _, R} <- Fs, R =/= none],
       fault_max := case maps:get(fault_max, C) of
			undefined -> 1;
			K -> K
		    end}.

merge_faults(Fs) ->
    Xs = lists:usort([X || {X, _, _} <- Fs]),
    [{X, lists:append([Ms || {X1, Ms, _} <- Fs, X1 =:= X]),
      hd([L || {X1, _, L} <- Fs, X1 =:= X])} || X <- Xs].

%% The simulation's rules on X.true, for every X of Xs: what it writes and
%% what it reads of them is the world's, the program's X is the sensor's.
world_writes([], C) -> C;
world_writes(Xs, C = #{sim := Sim}) ->
    True = fun R({field, L, {'WORD', L2, X}}) ->
		   case lists:member(X, Xs) of
		       true -> {field, L, {'WORD', L2, X ++ ".true"}};
		       false -> {field, L, {'WORD', L2, X}}
		   end;
	       R(T) when is_tuple(T) -> list_to_tuple([R(E) || E <- tuple_to_list(T)]);
	       R(L) when is_list(L), L =/= [], not is_integer(hd(L)) -> [R(E) || E <- L];
	       R(E) -> E
	   end,
    C#{rules := [case F =:= Sim of
		     true ->
			 R#{target := case lists:member(T, Xs) of
					  true -> T ++ ".true";
					  false -> T
				      end,
			    expr := True(E),
			    guard := case G of undefined -> G; _ -> True(G) end};
		     false -> R
		 end || R = #{file := F, target := T, expr := E, guard := G}
			    <- maps:get(rules, C)]}.

%% X.true in a property: the world's X when X has faults, else X itself --
%% with no fault the two are the same. An `inputs' annotation is about the
%% world: its X is X.true.
world({field, L, {part, _, {'WORD', _, X}, {'WORD', _, "true"}}}, Faulted, _) ->
    case lists:member(X, Faulted) of
	true  -> {field, L, {'WORD', L, X ++ ".true"}};
	false -> {field, L, {'WORD', L, X}}
    end;
world({field, L, {'WORD', L2, X}}, Faulted, true) ->
    case lists:member(X, Faulted) of
	true  -> {field, L, {'WORD', L2, X ++ ".true"}};
	false -> {field, L, {'WORD', L2, X}}
    end;
world(T, Fs, W) when is_tuple(T) ->
    list_to_tuple([world(E, Fs, W) || E <- tuple_to_list(T)]);
world(L, Fs, W) when is_list(L), L =/= [], not is_integer(hd(L)) ->
    [world(E, Fs, W) || E <- L];
world(X, _Fs, _W) -> X.

fault_modes(X, Ms0, Loc, Sigs, Written, Edges) ->
    Ms = [KV || KV = {K, _} <- Ms0, K =/= "hidden"],
    case Ms of
	[] -> {X, [], none};                   % `hidden' alone: see hidden/1
	_ -> fault_modes1(X, Ms, Loc, Sigs, Written, Edges)
    end.

fault_modes1(X, Ms, Loc, Sigs, Written, Edges) ->
    Bad = fun(Why) -> throw({varp_annotate, Loc, "faults", Why}) end,
    Sig = case maps:find(X, Sigs) of
	      {ok, S} -> S;
	      error -> Bad({not_modelled, X, [X]})
	  end,
    Kind = maps:get(kind, Sig),
    lists:member(Kind, [digital, analog, variable]) orelse
	Bad({not_an_input, X}),
    not maps:get(float, Sig, false) orelse Bad({float, X}),
    not lists:member(X, Written) orelse Bad({written, X}),
    not lists:member(X, Edges) orelse Bad({edge_pin, X}),
    Digital = maps:get(width, Sig) =:= 1,
    Ok = fun("stuck0", true) -> Digital;
	    ("stuck1", true) -> Digital;
	    ("invert", true) -> Digital;
	    ("stuck", V) -> is_integer(V);
	    ("offset", V) -> is_integer(V) andalso not Digital;
	    ("drift", V) -> is_integer(V) andalso V > 0 andalso not Digital;
	    ("delay", V) -> is_integer(V) andalso V > 0 andalso V =< 16;
	    ("frozen", true) -> true;
	    ("noise", true) -> true;
	    (_, _) -> false
	 end,
    Modes = [{M, V} || {M, V} <- Ms, M =/= "min", M =/= "max", V =/= false],
    [Ok(M, V) orelse Bad({syntax, M}) || {M, V} <- Modes],
    Range = case {proplists:get_value("min", Ms), proplists:get_value("max", Ms)} of
		{undefined, undefined} -> none;
		{Lo, Hi} -> {Lo, Hi}
	    end,
    Ordered = [{M, V} || M <- ?FAULT_ORDER, {M1, V} <- Modes, M1 =:= M],
    {X, Ordered, Range}.

%% What the faults add to the system: the bits, the helpers some modes keep,
%% the budget, and X as X.true seen through the active ones.
fault_block(C) ->
    case maps:get(fmodes, C, []) of
	[] -> range_block(C);
	Fs ->
	    Sigs = maps:get(sigs, C),
	    Bits = [{X, M} || {X, Ms} <- Fs, {M, _} <- Ms],
	    ["\n    // ---- faults: allowed for the run, active from some step on\n",
	     "    state ", lists:join(", ", [[fname("fa", X, M), ":1, ",
					     fname("ff", X, M), ":1"]
					    || {X, M} <- Bits]), ";\n",
	     [fault_helpers(X, Ms, maps:get(X, Sigs)) || {X, Ms} <- Fs],
	     [["    next  next(", fname("fa", X, M), ") == ", fname("fa", X, M), ";\n",
	       "    assume ", fname("ff", X, M), " <= ", fname("fa", X, M), ";\n",
	       case M of
		   "noise" -> "";
		   _ -> ["    next  next(", fname("ff", X, M), ") >= ",
			 fname("ff", X, M), ";\n"]
	       end] || {X, M} <- Bits],
	     "    assume [LTE ", integer_to_list(maps:get(fault_max, C)), "](",
	     lists:join(", ", [[fname("fa", X, M), " == 1"] || {X, M} <- Bits]),
	     ");\n",
	     [["    assume ", varp_name(X), " == ",
	       seen(X, Ms, maps:get(X, Sigs)), ";\n"] || {X, Ms} <- Fs],
	     range_block(C)]
    end.

range_block(C) ->
    [["    assume ", varp_name(N), " >= ", integer_to_list(Lo), " and ",
      varp_name(N), " <= ", integer_to_list(Hi), ";\n"]
     || {X, {Lo0, Hi0}} <- maps:get(franges, C, []),
	N <- [world_name(X, C)],
	{Lo, Hi} <- [{default(Lo0, 0), default(Hi0, (1 bsl 31) - 1)}]].

default(undefined, D) -> D;
default(V, _) -> V.

world_name(X, C) ->
    case lists:keymember(X, 1, maps:get(fmodes, C, [])) of
	true  -> X ++ ".true";
	false -> X
    end.

%% The states and inputs some modes need: a delay line, the value frozen,
%% the drift's offset, the noise.
fault_helpers(X, Ms, Sig) ->
    W = maps:get(width, Sig),
    Ty = decl_type(Sig),
    T = varp_name(X ++ ".true"),
    Max = integer_to_list((1 bsl W) - 1),
    [case M of
	 "delay" ->
	     Ds = [varp_name("u_dl_" ++ X ++ "_" ++ integer_to_list(I))
		   || I <- lists:seq(1, V)],
	     %% as if X.true had always been what it is at the start
	     ["    state ", lists:join(", ", [[D, ":", Ty] || D <- Ds]), ";\n",
	      [["    init  ", D, " == ", T, ";\n"] || D <- Ds],
	      "    next  next(", hd(Ds), ") == ", T, ";\n",
	      [["    next  next(", B, ") == ", A, ";\n"]
	       || {A, B} <- lists:zip(lists:droplast(Ds), tl(Ds))]];
	 "frozen" ->
	     H = varp_name("u_hd_" ++ X),
	     ["    state ", H, ":", Ty, ";\n",
	      "    next  next(", H, ") == (", fname("ff", X, M), " == 1 ? ", H,
	      " : ", varp_name(X), ");\n"];
	 "drift" ->
	     D = varp_name("u_dr_" ++ X),
	     R = integer_to_list(V),
	     ["    state ", D, ":", integer_to_list(W + 1), "/signed;\n",
	      "    init  ", D, " == 0;\n",
	      "    next  next(", D, ") <= ", D, " + ", R, " and next(", D,
	      ") >= ", D, " - ", R, " and next(", D, ") <= ", Max,
	      " and next(", D, ") >= -", Max, ";\n"];
	 "noise" ->
	     ["    input ", varp_name("u_nz_" ++ X), ":", Ty, ";\n"];
	 _ -> ""
     end || {M, V} <- Ms].

%% X as the program reads it: the first active override, else X.true
%% through the transforms that are active.
seen(X, Ms, Sig) ->
    W = maps:get(width, Sig),
    Max = integer_to_list((1 bsl W) - 1),
    Clamp = fun(E) -> ["((", E, ") < 0 ? 0 : ((", E, ") > ", Max, " ? ", Max,
		       " : (", E, ")))"] end,
    On = fun(M) -> [fname("ff", X, M), " == 1"] end,
    Base = lists:foldl(
	     fun({"delay", N}, E) ->
		     ["(", On("delay"), " ? ", varp_name("u_dl_" ++ X ++ "_" ++
							   integer_to_list(N)),
		      " : ", E, ")"];
		({"invert", _}, E) -> ["(", On("invert"), " ? 1 - ", E, " : ", E, ")"];
		({"offset", D}, E) ->
		     Add = case D < 0 of
			       true  -> [E, " - ", integer_to_list(-D)];
			       false -> [E, " + ", integer_to_list(D)]
			   end,
		     ["(", On("offset"), " ? ", Clamp(Add), " : ", E, ")"];
		({"drift", _}, E) ->
		     ["(", On("drift"), " ? ", Clamp([E, " + ", varp_name("u_dr_" ++ X)]),
		      " : ", E, ")"];
		(_, E) -> E
	     end, varp_name(X ++ ".true"), lists:reverse(Ms)),
    lists:foldl(
      fun({"noise", _}, E) -> ["(", On("noise"), " ? ", varp_name("u_nz_" ++ X), " : ", E, ")"];
	 ({"stuck0", _}, E) -> ["(", On("stuck0"), " ? 0 : ", E, ")"];
	 ({"stuck1", _}, E) -> ["(", On("stuck1"), " ? 1 : ", E, ")"];
	 ({"stuck", V}, E) -> ["(", On("stuck"), " ? ", integer_to_list(V), " : ", E, ")"];
	 ({"frozen", _}, E) -> ["(", On("frozen"), " ? ", varp_name("u_hd_" ++ X), " : ", E, ")"];
	 (_, E) -> E
      end, Base, lists:reverse(Ms)).

%%% ------------------------------------------------------------ objects
%%%
%%% An object is its module's body once per instance, the way the runtime makes
%%% it: every member renamed `s1.X', the instance's own State, its #states
%%% numbered from 3 in the module. The instance line's bindings become what
%%% the runtime makes of them:
%%%
%%%   X <- E, X = E   on a `#local X in'  the local's formula (E read outside)
%%%   X <- E          on a variable       a rule X = E, in every state
%%%   X = E           on a variable       a rule X = E in the instance's INIT
%%%   T.period = P    on a timer          its period
%%%
%%% A main rule's `s1.X' becomes the name `s1.X', so after this the program is
%%% flat and translates like any other. {scope, I} marks where an instance's
%%% body is, for its State and its loose rules.
%%% ARRAYS are one name per element, before anything else: `#digital U[5]'
%%% declares U[0] .. U[4], and `U[2]' read or written at an index the
%%% compiler can count is that one -- `[i=0..4]' has already made the index a
%%% number. U alone is U[0], as it is to the runtime. An index only the run
%%% knows is left alone, and its rule is not modelled.
arrays_of(Ast) ->
    maps:from_list([{A, list_to_integer(N)}
		    || {K, _, {'WORD', _, A}, {array_size, _, {'INT', _, N}}, _, _, _}
			   <- Ast, K =:= digital orelse K =:= analog orelse
				       K =:= variable]).

scalar(X, Arrs) when map_size(Arrs) =:= 0 -> X;
scalar(Ast, Arrs) when is_list(Ast), Ast =/= [], not is_integer(hd(Ast)) ->
    lists:append([scalar_item(X, Arrs) || X <- Ast]);
scalar(E, Arrs) -> scalar_expr(E, Arrs).

scalar_item({K, Ln, {'WORD', L2, A}, {array_size, _, {'INT', _, N}}, Res, Opts, X},
	    _Arrs) when K =:= digital; K =:= analog; K =:= variable ->
    [{K, Ln, {'WORD', L2, elem(A, I)}, scalar, Res, Opts, X}
     || I <- lists:seq(0, list_to_integer(N) - 1)];
scalar_item(X, Arrs) -> [scalar_expr(X, Arrs)].

scalar_expr({field, L, {index, L2, {'WORD', L3, A}, Ix}} = F, Arrs)
  when is_map_key(A, Arrs) ->
    case const_ix(Ix) of
	{ok, I} when I >= 0 -> {field, L, {'WORD', L3, elem(A, min(I, maps:get(A, Arrs) - 1))}};
	_ -> setelement(3, F, {index, L2, {'WORD', L3, A}, scalar_expr(Ix, Arrs)})
    end;
scalar_expr({field, L, {'WORD', L2, A}}, Arrs) when is_map_key(A, Arrs) ->
    {field, L, {'WORD', L2, elem(A, 0)}};
scalar_expr(T, Arrs) when is_tuple(T) ->
    list_to_tuple([scalar_expr(X, Arrs) || X <- tuple_to_list(T)]);
scalar_expr(L, Arrs) when is_list(L), L =/= [], not is_integer(hd(L)) ->
    [scalar_expr(X, Arrs) || X <- L];
scalar_expr(X, _Arrs) -> X.

elem(A, I) -> A ++ "[" ++ integer_to_list(I) ++ "]".

%% An index the compiler can count: numbers and + - * of them.
const_ix({'INT', _, S}) -> num_of(S);
const_ix({'-', _, X}) -> case const_ix(X) of {ok, V} -> {ok, -V}; E -> E end;
const_ix({Op, _, A, B}) when Op =:= '+'; Op =:= '-'; Op =:= '*' ->
    case {const_ix(A), const_ix(B)} of
	{{ok, X}, {ok, Y}} -> {ok, case Op of '+' -> X + Y; '-' -> X - Y; '*' -> X * Y end};
	_ -> none
    end;
const_ix(_) -> none.

expand(Ast) ->
    {Mods, Rest} = modules(Ast, #{}, []),
    {Out, _} =
	lists:mapfoldl(
	  fun(X = {source, _, F}, _Cur) -> {[X], F};
	     ({object, Ln, {'WORD', _, M}, {'WORD', _, I}, Binds}, Cur) ->
		  case maps:find(M, Mods) of
		      {ok, {F, Body}} ->
			  {[{source, 0, F}] ++ instance(Ln, I, Body, outside(Binds), Mods) ++
			       [{source, 0, Cur}], Cur};
		      error -> throw({instances_not_modelled, [M]})
		  end;
	     (X, Cur) -> {[outside(X)], Cur}
	  end, undefined, Rest),
    lists:append(Out).

%% A module's body, and the file it is written in, for its lines.
modules([{module, _, {'WORD', _, M}} | T], Mods, Acc) ->
    {Body, T1} = body(T, 0, []),
    F = case [X || {source, _, X} <- Acc] of [Last | _] -> Last; [] -> undefined end,
    modules(T1, Mods#{M => {F, Body}},
	    lists:reverse([X || X = {states, _, _} <- Body]) ++ Acc);
modules([{module, _, {'WORD', _, M}, _} | _], _Mods, _Acc) ->
    throw({instances_not_modelled, [M]});
modules([X | T], Mods, Acc) -> modules(T, Mods, [X | Acc]);
modules([], Mods, Acc) -> {Mods, lists:reverse(Acc)}.

%% Up to the module's own #end: an #in or #when inside opens one of its own.
body([{'end', _} | T], 0, Acc) -> {lists:reverse(Acc), T};
body([X = {'end', _} | T], D, Acc) -> body(T, D - 1, [X | Acc]);
body([X | T], D, Acc) when element(1, X) =:= in; element(1, X) =:= 'when' ->
    body(T, D + 1, [X | Acc]);
body([X | T], D, Acc) -> body(T, D, [X | Acc]);
body([], _D, Acc) -> {lists:reverse(Acc), []}.

%% Outside every module: `s1.X' is a name.
outside({fld, L, {'WORD', _, I}, {'WORD', _, N}}) -> {'WORD', L, I ++ "." ++ N};
outside(T) when is_tuple(T) -> list_to_tuple([outside(X) || X <- tuple_to_list(T)]);
outside(L) when is_list(L), L =/= [], not is_integer(hd(L)) -> [outside(X) || X <- L];
outside(X) -> X.

%% Binds are read where the object is made, and arrive renamed for that.
instance(Ln, I, Body, Binds, Mods) ->
    Members = [N || X <- Body, ?IS_DECL(element(1, X)),
		    {'WORD', _, N} <- [element(3, X)]],
    Objs = [N || {object, _, _, {'WORD', _, N}, _} <- Body],
    Q = fun(N) -> I ++ "." ++ N end,
    Ren = fun R({field, L, {'WORD', L2, N}}) ->
		  case lists:member(N, Members) orelse N =:= "State" of
		      true  -> {field, L, {'WORD', L2, Q(N)}};
		      false -> {field, L, {'WORD', L2, N}}
		  end;
	      R({fld, L, {'WORD', _, O}, {'WORD', _, N}}) ->   % an object of ours
		  case lists:member(O, Objs) of
		      true  -> {'WORD', L, Q(O ++ "." ++ N)};
		      false -> {'WORD', L, O ++ "." ++ N}
		  end;
	      R({part, L, {'WORD', L2, N}, P}) ->
		  case lists:member(N, Members) of
		      true  -> {part, L, {'WORD', L2, Q(N)}, P};
		      false -> {part, L, {'WORD', L2, N}, P}
		  end;
	      R(T) when is_tuple(T) -> list_to_tuple([R(X) || X <- tuple_to_list(T)]);
	      R(L) when is_list(L), L =/= [], not is_integer(hd(L)) -> [R(X) || X <- L];
	      R(X) -> X
	  end,
    Bound = [{N, E} || {_, _, {field, _, {'WORD', _, N}}, E} <- Binds],
    Period = [{N, E} || {'=', _, {field, _, {part, _, {'WORD', _, N},
						 {'WORD', _, "period"}}}, E} <- Binds],
    Decl = fun({local, L, {'WORD', L2, N}, Res, Opts, E}) ->
		   E1 = case proplists:get_value(dir, Opts) of
			    in -> proplists:get_value(N, Bound, E);
			    _  -> Ren(E)
			end,
		   {local, L, {'WORD', L2, Q(N)}, Res, Opts, E1};
	      ({timer, L, {'WORD', L2, N}, P, Start}) ->
		   {timer, L, {'WORD', L2, Q(N)},
		    proplists:get_value(N, Period, Ren(P)), Start};
	      (X) ->
		   setelement(3, Ren(X), {'WORD', element(2, element(3, X)),
					  Q(element(3, element(3, X)))})
	   end,
    IsLocal = fun(N) -> lists:any(fun({local, _, {'WORD', _, M}, _, _, _}) -> M =:= N;
				     (_) -> false end, Body)
	      end,
    Set = fun(L, N, E) -> {rule, L, [{'=', L, {field, L, {'WORD', L, Q(N)}}, E}],
			   undefined}
	  end,
    Reactive = [Set(L, N, E) || {'<-', L, {field, _, {'WORD', _, N}}, E} <- Binds,
				not IsLocal(N)],
    Static = [Set(L, N, E) || {'=', L, {field, _, {'WORD', _, N}}, E} <- Binds,
			      not IsLocal(N)],
    [{scope, I}] ++
	[Decl(X) || X <- Body, ?IS_DECL(element(1, X))] ++
	[{in, Ln, always}] ++ Reactive ++ [{'end', Ln}] ++
	[{in, Ln, {I, ["INIT"]}}] ++ Static ++ [{'end', Ln}] ++
	lists:append(
	  [case X of
	       {in, L, Ns} -> [{in, L, {I, [N || {'WORD', _, N} <- Ns]}}];
	       {object, L, {'WORD', _, M}, {'WORD', _, I2}, B2} ->
		   case maps:find(M, Mods) of
		       {ok, {_, Body2}} ->
			   B3 = [{Op, Lb, Tgt, Ren(E)} || {Op, Lb, Tgt, E} <- B2],
			   instance(L, Q(I2), Body2, B3, Mods) ++ [{scope, I}];
		       error -> throw({instances_not_modelled, [M]})
		   end;
	       _ -> [Ren(X)]
	   end || X <- Body, not ?IS_DECL(element(1, X)),
		  element(1, X) =/= states]) ++
	[{scope, ""}].

%% The input buffers on a CAN id a replay can send to: [{Name, Id, Size}]. The
%% id is the declaration's, or what an unconditional `B.id = X' sets it to.
frames(Ast, C) ->
    Bufs = maps:get(bufs, C),
    Ids = lists:foldl(
	    fun({buffer, _, {'WORD', _, B}, _, _, Tr}, Acc) ->
		    case lists:keyfind(can, 1, Tr) of
			{can, E} -> Acc#{B => rng(E, C)};
			false    -> Acc
		    end;
	       ({rule, _, [{'=', _, {field, _, {part, _, {'WORD', _, B},
						 {'WORD', _, "id"}}}, E}],
		 undefined}, Acc) when is_map_key(B, Acc) ->
		    Acc#{B => rng(E, C)};
	       (_, Acc) -> Acc
	    end, #{}, Ast),
    [{B, Id, maps:get(B, Bufs)} || {B, {ok, {Id, Id}}} <- lists:sort(maps:to_list(Ids)),
				  is_map_key(B, Bufs)].

system_name(In) -> varp_name(filename:basename(filename:rootname(In))).

%%% ------------------------------------------------------------ asking varp
%%%
%%% bmc(Text, Args, VarpSh) writes the model and runs `varp bmc Args' on it.
%%% The answer:
%%%
%%%     {found, K, Rows}    a trace to bound K; Rows = [[{Name, Value}]] from
%%%                         step 0, Value an integer or '-' (any value does)
%%%     {proved, N}         --induction: no trace at any bound, proved by
%%%                         N-induction (N = 0: no step leads out of the
%%%                         property, whatever came before it)
%%%     {none, Out}         no trace up to --k-max (% 0), or varp said UNKNOWN
%%%     {error, Out}        anything else, varp's last lines as text

%% How to run varp: VARP_SH when it is set, else varp's own main/1 in an erl
%% of the running system's -- the same erts, so it works in a checkout and in
%% a packaged system alike, wherever varp is on the code path. main/1 halts,
%% which is why it is not called in this node. none: no varp at all.
varp_cmd() ->
    case os:getenv("VARP_SH") of
	false ->
	    case code:which(varp) of
		non_existing -> none;
		Beam ->
		    Erl = filename:join([code:root_dir(), "bin", "erl"]),
		    lists:flatten(
		      [Erl, " -noshell -pa ", filename:dirname(Beam),
		       " -eval \"varp:main(init:get_plain_arguments())\" -extra"])
	    end;
	Sh -> Sh
    end.

bmc(Text, Args, VarpSh) -> bmc(Text, Args, VarpSh, fun(_) -> ok end).

%% As bmc/3, and Tell(#{k, vars, bound, clauses}) how far varp has got,
%% from its log, a few times a second. A `cancel' message to the process
%% running it ends varp and the process with it (exit cancelled): the
%% solver's pane stops a run so, the lines and the answers so far kept.
bmc(Text, Args, VarpSh, Tell) ->
    Tmp = filename:join(tmp_dir(), "csp_varp_" ++
			    integer_to_list(erlang:unique_integer([positive])) ++
			    ".varp"),
    ok = file:write_file(Tmp, Text),
    Port = open_port({spawn, VarpSh ++ " --log info " ++ Args ++ " " ++ Tmp},
		     [{line, 4096}, exit_status, stderr_to_stdout, hide]),
    R = try read_varp(Port, Tell, #{}, erlang:monotonic_time(millisecond) - 1000, [], [])
	after file:delete(Tmp)
	end,
    case R of
	cancelled -> exit(cancelled);
	Out -> trace(Out)
    end.

%% varp's output with its log taken out -- what bmc/3 has always read --
%% the log told as progress on the way.
read_varp(Port, Tell, P, Last, Line, Acc) ->
    receive
	{Port, {data, {noeol, T}}} -> read_varp(Port, Tell, P, Last, Line ++ T, Acc);
	{Port, {data, {eol, T}}} ->
	    L = Line ++ T,
	    case progress(L, P) of
		{log, P1} ->
		    Now = erlang:monotonic_time(millisecond),
		    case P1 =/= P andalso Now - Last >= 200 of
			true -> Tell(P1), read_varp(Port, Tell, P1, Now, [], Acc);
			false -> read_varp(Port, Tell, P1, Last, [], Acc)
		    end;
		out -> read_varp(Port, Tell, P, Last, [], [L | Acc])
	    end;
	{Port, {exit_status, _}} ->
	    lists:flatten(lists:join("\n", lists:reverse(Acc)));
	cancel ->
	    kill_port(Port),
	    cancelled
    end.

kill_port(Port) ->
    case erlang:port_info(Port, os_pid) of
	{os_pid, Pid} -> os:cmd("kill -9 " ++ integer_to_list(Pid));
	undefined -> ok
    end,
    try port_close(Port) catch _:_ -> ok end.

%% A line of varp's --log info: {log, Progress} -- `#clauses:N', `bound: B
%% [b/V]', `bmc: k=K ...' (k K done) -- or out, what the answer is read
%% from.
progress("pass " ++ _, P) -> {log, P};
progress(" |" ++ _, P) -> {log, P};
progress("    |" ++ L, P) ->
    case string:trim(L) of
	"#clauses:" ++ R -> {log, P#{clauses => int(R)}};
	"bound: " ++ R ->
	    case string:lexemes(R, " [/]") of
		[_, B, V | _] -> {log, P#{bound => int(B), vars => int(V)}};
		_ -> {log, P}
	    end;
	_ -> {log, P}
    end;
progress("bmc: k=" ++ R, P) -> {log, P#{k => int(R) + 1}};
progress("bmc: k-induction" ++ _, P) -> {log, P#{k => 0}};
progress("bmc: incremental" ++ _, P) -> {log, P};
progress("bmc: no initial state" ++ _, P) -> {log, P};
progress(_, _P) -> out.

int(T) ->
    case string:to_integer(T) of
	{I, _} when is_integer(I) -> I;
	_ -> 0
    end.

%% The question to model M -- Prop is "" for the invariants or
%% "--property <name>_reach" -- as bmc/3 answers it, a trace by the
%% program's names, or a proof. The model is asked first whether it runs at
%% all: one with no transitions has no trace, and induction proves anything
%% about it. That is `{no_transitions, Blame}', Blame the assumptions
%% written by hand that make it so -- see blame/4.
prove(M, Prop, K, Timeout, VarpSh) ->
    prove(M, Prop, K, Timeout, VarpSh, fun(_) -> ok end).

%% Tell: as bmc/4.
%%
%% A reach goal is searched for first, plain bmc from the initial state in
%% varp's incremental database, and only when no trace exists up to K is
%% k-induction asked to prove the goal unreachable. Induction at every k
%% also searches a step case from an arbitrary state, which for a reach
%% goal is satisfiable until the goal is found and is the expensive search
%% (the pilot model's trace at k=16 takes minutes plain, and the step case
%% of k=5 alone did not end within varp's timeout). An invariant goes to
%% induction directly: its base cases are the search for a violation.
prove(M = #{text := Text}, Prop, K, Timeout, VarpSh, Tell) ->
    T = " --timeout " ++ integer_to_list(Timeout) ++ 
	" --use-phase=true --phase=auto" ++ " bmc ",
    KMax = " --k-max " ++ integer_to_list(K),
    case runs(Text, T, VarpSh, Tell) of
	true ->
	    case is_reach(Prop) andalso
		bmc(Text, T ++ Prop ++ KMax, VarpSh, Tell) of
		false ->
		    named(bmc(Text, T ++ "--induction " ++ Prop ++ KMax, VarpSh, Tell), M);
		{none, _} ->
		    named(bmc(Text, T ++ "--induction " ++ Prop ++ KMax, VarpSh, Tell), M);
		Found ->
		    named(Found, M)
	    end;
	false -> {no_transitions, blame(Text, T, VarpSh, Tell)};
	Error -> Error
    end.

is_reach(Prop) ->
    string:find(Prop, "_reach") =/= nomatch.

runs(Text, T, VarpSh, Tell) ->
    case bmc(Text, T ++ "--runs --k-min 2 --k-max 2 --trace false", VarpSh, Tell) of
	{found, _, _} -> true;
	{none, _} -> false;
	Error -> Error
    end.

%% Which of the assumptions written by hand -- `#annotate varp assume' and
%% `inputs', the solver's every-cycle lines -- leave the model without a
%% run: each one that, taken out alone, lets it run, by the note it is
%% written with ("line 24: [LTE 1](!B1, !B2, !B3)"). When no single one
%% does, all of them, if together they do; [] when the rules themselves
%% have no run.
blame(Text, T, VarpSh, Tell) ->
    Ls = string:split(Text, "\n", all),
    Hand = [L || L <- Ls, string:prefix(L, "    assume    ") =/= nomatch],
    Without = fun(Out) -> runs(lists:join("\n", Ls -- Out), T, VarpSh, Tell) end,
    case [L || L <- Hand, Without([L]) =:= true] of
	[] when Hand =/= [] ->
	    case Without(Hand) of
		true -> notes(Hand);
		_ -> []
	    end;
	One -> notes(One)
    end.

%% The notes, each once: an `inputs' line is several assumptions.
notes(Ls) ->
    lists:usort([string:trim(N) || L <- Ls,
				   [_, N] <- [string:split(L, ";   // ")]]).

%% A trace's columns by the program's names: varp writes s1.X as s1_X. One
%% `#annotate varp X hidden' is left out.
named({found, K, Rows}, M = #{names := Ns}) ->
    Hidden = maps:get(hidden, M, []),
    {found, K, [[{N, V} || {C, V} <- R, N <- [maps:get(C, Ns, C)],
			   not lists:member(N, Hidden)] || R <- Rows]};
named(R, _M) -> R.

tmp_dir() ->
    case os:getenv("TMPDIR") of
	false -> "/tmp";
	D     -> D
    end.

%% varp's printed trace: `bmc: counterexample at k=5' (or `run at'), a header
%% of names, one row per step, `% 1'. Or `bmc: proved by 2-induction'.
trace(Out) ->
    Lines = string:split(Out, "\n", all),
    case lists:dropwhile(fun(L) -> string:find(L, "bmc: ") =:= nomatch end,
			 Lines) of
	["bmc: proved by " ++ N | _] ->
	    {I, _} = string:to_integer(N),
	    {proved, I};
	[Verdict, Head | Rest] ->
	    case string:split(Verdict, "k=") of
		[_, KText] ->
		    {K, _} = string:to_integer(KText),
		    Names = string:lexemes(Head, " "),
		    Rows = [row(Names, string:lexemes(R, " "))
			    || R <- Rest, is_row(R)],
		    {found, K, Rows};
		_ -> {error, tail(Out)}
	    end;
	_ ->
	    case string:find(Out, "% 0") =/= nomatch orelse
		string:find(Out, "% UNKNOWN") =/= nomatch of
		true  -> {none, tail(Out)};
		false -> {error, tail(Out)}
	    end
    end.

is_row(R) ->
    case string:lexemes(R, " ") of
	[S | _] -> lists:all(fun(C) -> C >= $0 andalso C =< $9 end, S);
	[]      -> false
    end.

%% The step number first; a row may lack the trailing `input' column.
row(Names, [_Step | Vals]) ->
    [{N, cell(V)} || {N, V} <- lists:zip(tl(Names),
					 lists:sublist(Vals, length(Names) - 1)
					 ++ lists:duplicate(
					      max(0, length(Names) - 1 -
						     length(Vals)), "-"))].

cell("-") -> '-';
cell(V) ->
    case string:to_integer(V) of
	{I, ""} -> I;
	_ ->
	    case string:to_float(V) of
		{F, ""} -> F;
		_ -> V
	    end
    end.

tail(Out) ->
    string:trim(lists:flatten(lists:join("\n", lists:sublist(
						 lists:reverse(string:split(Out, "\n", all)), 1, 4)))).

%%% States are numbered GLOBALLY BY NAME -- measured: with global `on off' at
%%% 3 and 4, a module declaring `on off' gets 3 and 4 too, while a module with
%%% its own names continues the sequence at 5. So a module's #states stay in
%%% the one list, where the module is written (see expand/1), and only the
%%% State VARIABLE is per instance. (csp.h's csp_statedecl_t comment says each
%%% module is numbered "from 3 again, independently" -- the runtime does not do
%%% that.)

%%% ---------------------------------------------------------------- collect
%%%
%%% The parse tree is a FLAT list in which {in,_,States}, {'when',_,X} and
%%% {'end',_} bracket the blocks, so the walk carries the open blocks as a
%%% stack rather than recursing. A rule's gate is the innermost #in; every
%%% #when around it is part of its guard -- the block runs only while its
%%% condition holds, read from the committed state like any guard. #when was
%%% once skipped here, and its #end closed the #in around it: the rules in
%%% `#when Measuring' ran every cycle in the model.

collect(Ast) ->
    collect(Ast, undefined).

collect(Ast, Top) ->
    collect(Ast, Top, []).

%% Top is the file being translated: its own lines are plain numbers.
collect(Ast, Top, Opts) ->
    C = #{sigs => #{}, order => [], fields => #{}, states => [], rules => [], blocks => [],
	  consts => #{}, locals => #{}, lorder => [], bufs => #{}, props => [],
	  timers => [], top => Top, file => Top, scope => "", insts => [],
	  faults => [], fault_max => proplists:get_value(fault_max, Opts),
	  params => proplists:get_value(params, Opts, free),
	  sim => proplists:get_value(sim, Opts), dt => {0, none}},
    C1 = cycle_assumes(proplists:get_value(cycle_assumes, Opts, []),
		       question(proplists:get_value(reach, Opts),
				lists:foldl(fun item/2, C, Ast))),
    Arrs = proplists:get_value(arrays, Opts, #{}),
    finish(C1#{props := [P#{expr := scalar(E, Arrs)}
			 || P = #{expr := E} <- maps:get(props, C1)]}).

%% What is asked to hold in every cycle, beside the question: the solver's
%% `assume' lines and the invariants it has proved. Cycles as a reach reads
%% them (see the top), so `HallMotion => HallLight'' is one.
cycle_assumes(Ss, C) ->
    C#{props := maps:get(props, C) ++
	   [#{kind => "cycle", text => S, line => 0, file => "assume",
	      expr => prop_expr("reach", S, 0, "assume")} || S <- Ss]}.

%% A reach asked from outside the source wins over the one written in it.
question(undefined, C) -> C;
question(S, C) ->
    P = #{kind => "reach", text => S, line => 0, file => "goal",
	  expr => prop_expr("reach", S, 0, "goal")},
    C#{props := [Q || Q = #{kind := K} <- maps:get(props, C),
		      K =/= "reach"] ++ [P]}.

%% Where an imported file starts, and where its importer picks up again.
item({source, _Ln, File}, C) ->
    C#{file := File};

item({states, _Ln, Names}, C) ->
    C#{states := maps:get(states, C) ++ [N || {'WORD', _, N} <- Names]};

%% Where an instance's body starts (see expand/1) and where it ends ("").
item({scope, I}, C = #{insts := Is}) ->
    C#{scope := I,
       insts := case I =:= "" orelse lists:member(I, Is) of
		    true  -> Is;
		    false -> Is ++ [I]
		end};

item({in, _Ln, X}, C = #{blocks := Bs}) when is_tuple(X); X =:= always ->
    C#{blocks := [{in, X} | Bs]};
item({in, _Ln, Names}, C = #{blocks := Bs}) ->
    C#{blocks := [{in, [N || {'WORD', _, N} <- Names]} | Bs]};

item({'when', _Ln, X}, C = #{blocks := Bs}) ->
    C#{blocks := [{'when', X} | Bs]};

item({'end', _Ln}, C = #{blocks := Bs}) ->
    C#{blocks := case Bs of [_ | T] -> T; [] -> [] end};

%% A #constant or #define is a compile-time number: a varp `define'. Note the
%% arities -- #constant has an array slot, #define has neither type nor width.
item({constant, _Ln, {'WORD', _, Name}, scalar, _Res, _Opts, Expr}, C) ->
    add_fconst(Name, Expr, add_const(Name, Expr, C));
item({define, _Ln, {'WORD', _, Name}, Expr}, C) ->
    add_fconst(Name, Expr, add_const(Name, Expr, C));

%% A #param is a setting, frozen for the run but free across runs (see the top).
%% A float one is Q16.16, see FLOATS.
item({param, _Ln, {'WORD', _, Name}, Res, Opts, Expr}, C) ->
    case {maps:get(params, C), proplists:get_value(type, Opts)} of
	{fixed, float} -> add_fconst(Name, Expr, C);
	{fixed, _} -> add_const(Name, Expr, C);
	{free, _}  -> add_sig(Name, param, Res, Opts, Expr, C)
    end;

item({Kind, _Ln, {'WORD', _, Name}, scalar, Res, Opts, Expr}, C)
  when Kind =:= digital; Kind =:= analog; Kind =:= variable ->
    case proplists:get_value(type, Opts) of
	string -> C;
	_      -> add_sig(Name, Kind, Res, Opts, Expr, C)
    end;

%% A #local with a formula is inlined where it is read. `#local X in', bound by
%% an instance, has none -- and instances are refused anyway.
item({local, _Ln, {'WORD', _, Name}, Res, Opts, Expr}, C)
  when Expr =/= undefined ->
    case proplists:get_value(type, Opts) of
	string -> C;
	T ->
	    L = #{expr => Expr, width => width_of(local, Res),
		  signed => signed_of(local, Res, Opts), float => T =:= float},
	    C#{locals := maps:put(Name, L, maps:get(locals, C)),
	       lorder := maps:get(lorder, C) ++ [Name]}
    end;

%% An input buffer: its bytes and .rx, all free. An output buffer is written by
%% rules this translator does not model, and reading one is not translated.
item({buffer, _Ln, {'WORD', _, Name}, {'INT', _, Size}, Opts, _Tr}, C) ->
    case proplists:get_value(dir, Opts) of
	in -> C#{bufs := maps:put(Name, list_to_integer(Size),
				  maps:get(bufs, C))};
	_  -> C
    end;

%% A timer, see TIME at the top. Its period is resolved in finish/1, when
%% every #param and #define is known.
item({timer, _Ln, {'WORD', _, Name}, Period, Start}, C) ->
    On = case const_of(Start) of {ok, V} -> V =/= 0; none -> false end,
    C#{timers := maps:get(timers, C) ++ [{Name, Period, On}]};

%% A #field over an input buffer is its bits of the buffer's bytes, in the
%% order csp_bits.h reads them (see field_text/2). One over another buffer is
%% not modelled.
item({field, _Ln, {'WORD', _, Name}, Res, Opts, {'WORD', _, B}, Range}, C) ->
    case maps:is_key(B, maps:get(bufs, C)) of
	true ->
	    {Pos, N} = case Range of
			   {'INT', _, P} -> {list_to_integer(P),
					     case Res of
						 {'INT', _, W} -> list_to_integer(W);
						 _ -> 1
					     end};
			   {range, _, {'INT', _, Lo}, {'INT', _, Hi}} ->
			       {list_to_integer(Lo),
				list_to_integer(Hi) - list_to_integer(Lo) + 1}
		       end,
	    F = #{buf => B, pos => Pos, n => N,
		  big => lists:member({endian, big}, Opts),
		  signed => signed_of(field, Res, Opts)},
	    case N =< 32 andalso (Pos + N) =< 8 * maps:get(B, maps:get(bufs, C)) of
		true -> C#{fields => maps:put(Name, F, maps:get(fields, C, #{}))};
		false -> C
	    end;
	false -> C
    end;

%% Anything else declared -- arrays, modules -- is not modelled. Rules
%% that mention them are caught by unmodellable/1 below.
item({rule, Ln, Assigns, Guard}, C) ->
    lists:foldl(fun(A, Ci) -> assign(A, Ln, Guard, Ci) end, C, Assigns);

%% A property, see the top. Only parsed here: whether it translates depends on
%% declarations that may come later, so finish/1 checks it.
item({annotate, Ln, {'WORD', _, "varp"}, {'WORD', _, "inputs"}, {'STR', _, S}}, C) ->
    F = imported(C),
    C#{props := maps:get(props, C) ++
           [#{kind => "cycle", text => T, line => Ln, file => F, world => true,
              expr => prop_expr("reach", T, Ln, F)} || T <- inputs(S, Ln, F)]};
%% FAULTS, see fault_modes/1: `#annotate varp Enable stuck0=true delay=3',
%% and the budget `#annotate varp faults max=1'.
item({annotate, Ln, {'WORD', _, "varp"}, {'WORD', _, "faults"}, KVs}, C)
  when is_list(KVs) ->
    case [V || {{'WORD', _, "max"}, {'INT', _, V}} <- KVs] of
	[K] when length(KVs) =:= 1 ->
	    case maps:get(fault_max, C) of
		undefined -> C#{fault_max := list_to_integer(K)};
		_ -> C                          % asked from outside: it wins
	    end;
	_ -> throw({varp_annotate, loc_text(Ln, imported(C)), "faults",
		    {syntax, "faults max=K"}})
    end;
%% CYCLE TIME: `#annotate varp dt max=20 min=1', the ms a cycle can take.
%% u_dt is any amount without it -- a cycle that lasts a second, past a
%% sensor's window -- and with it, what the hardware promises: a proof then
%% holds for a program run at least that often.
item({annotate, Ln, {'WORD', _, "varp"}, {'WORD', _, "dt"}, KVs}, C)
  when is_list(KVs) ->
    Bad = fun() -> throw({varp_annotate, loc_text(Ln, imported(C)), "dt",
			  {syntax, "dt max=N min=N"}})
	  end,
    lists:foldl(fun({{'WORD', _, "max"}, {'INT', _, V}}, Ci = #{dt := {Lo, _}}) ->
			Ci#{dt := {Lo, list_to_integer(V)}};
		   ({{'WORD', _, "min"}, {'INT', _, V}}, Ci = #{dt := {_, Hi}}) ->
			Ci#{dt := {list_to_integer(V), Hi}};
		   (_, _) -> Bad()
		end, C, KVs);
item({annotate, Ln, {'WORD', _, "varp"}, {'WORD', _, X}, KVs}, C)
  when is_list(KVs) ->
    F = imported(C),
    Ms = [{K, kv_value(V)} || {{'WORD', _, K}, V} <- KVs],
    C#{faults := maps:get(faults, C) ++ [{X, Ms, loc_text(Ln, F)}]};
item({annotate, Ln, {'WORD', _, "varp"}, {'WORD', _, Kind}, {'STR', _, S}}, C) ->
    F = imported(C),
    lists:member(Kind, ["invariant", "assume", "reach", "eventually"]) orelse
	throw({varp_annotate, loc_text(Ln, F), Kind, unknown_kind}),
    P = #{kind => Kind, text => S, line => Ln, file => F,
	  expr => prop_expr(Kind, S, Ln, F)},
    C#{props := maps:get(props, C) ++ [P]};

item(_Other, C) ->
    C.

%% The string is an expression, so it is handed to the parser as the body of a
%% #define -- the grammar has one root, and this reuses it. Scanning from Ln
%% keeps the annotation's line in every error.
%% A COUNT over conditions is varp's own, written as varp writes it: the
%% whole string `[LTE 1](!K1, !K2, !K3)' -- at most one of these holds. It is
%% what says that one hand presses one key of a keypad at a time, as an
%% assume. Each argument is a candyspeak condition, checked like any other.
%% The quantifiers are varp's: LTE GTE LT GT EQ NEQ, and ONE NONE ALL ANY
%% PARITY ODD EVEN without a count.
prop_expr(Kind, S, Ln, F) ->
    case re:run(S, "^\\s*\\[\\s*([A-Z]+)\\s*([0-9]*)\\s*\\]\\s*\\((.*)\\)\\s*$",
		[{capture, all_but_first, list}, dotall]) of
	{match, [Q, N, Args]} ->
	    {card, Q, N, [prop_expr1(Kind, A, Ln, F) || A <- args(Args)]};
	nomatch ->
	    prop_expr1(Kind, S, Ln, F)
    end.

%% `inputs': the names, then the counts over them -- each a count in varp's
%% form, its arguments candyspeak, to be assumed in every cycle.
inputs(S, Ln, F) ->
    Bad = fun(Why) -> throw({varp_annotate, loc_text(Ln, F), "inputs", Why}) end,
    {Names, Cs} = case string:split(S, ":") of
                      [A, B] -> {string:lexemes(A, " ,\t"),
                                 [string:trim(X) || X <- string:lexemes(B, ",")]};
                      _ -> Bad({syntax, "names : counts"})
                  end,
    Names =/= [] orelse Bad({syntax, "no names"}),
    Low = lists:member("low", Cs),
    not (Low andalso lists:member("high", Cs)) orelse Bad({syntax, "low and high"}),
    Held = fun(X) when Low -> "!" ++ X; (X) -> X end,
    Press = fun(X) when Low -> "falling(" ++ X ++ ")"; (X) -> "rising(" ++ X ++ ")" end,
    Release = fun(X) when Low -> "rising(" ++ X ++ ")"; (X) -> "falling(" ++ X ++ ")" end,
    Of = #{"down" => Held,
           "events" => fun(X) -> "rising(" ++ X ++ ") || falling(" ++ X ++ ")" end,
           "presses" => Press, "releases" => Release},
    Qs = #{"<=" => "LTE", "<" => "LT", "==" => "EQ", ">=" => "GTE", ">" => "GT"},
    [case re:run(Cnt, "^(down|events|presses|releases)\\s*(<=|<|==|>=|>)\\s*([0-9]+)$",
                 [{capture, all_but_first, list}]) of
         {match, [What, Op, N]} ->
             Arg = maps:get(What, Of),
             lists:flatten(["[", maps:get(Op, Qs), " ", N, "](",
                            lists:join(", ", [Arg(X) || X <- Names]), ")"]);
         nomatch -> Bad({syntax, Cnt})
     end || Cnt <- Cs, Cnt =/= "low", Cnt =/= "high"].

%% Split at the commas that are not inside parentheses.
args(S) -> args(S, 0, [], []).

args([], _D, Cur, Acc) -> lists:reverse([lists:reverse(Cur) | Acc]);
args([$, | T], 0, Cur, Acc) -> args(T, 0, [], [lists:reverse(Cur) | Acc]);
args([$( | T], D, Cur, Acc) -> args(T, D + 1, [$( | Cur], Acc);
args([$) | T], D, Cur, Acc) -> args(T, D - 1, [$) | Cur], Acc);
args([C | T], D, Cur, Acc) -> args(T, D, [C | Cur], Acc).

prop_expr1(Kind, S0, Ln, F) ->
    Bad = fun(Why) -> throw({varp_annotate, loc_text(Ln, F), Kind, Why}) end,
    S = implies(primes(S0)),
    case candyspeak_scan:string("#define P_ " ++ S ++ "\n", Ln) of
	{ok, Ts, _} ->
	    case candyspeak_parse:parse(Ts) of
		{ok, [{define, _, _, E}]} -> outside(E);   % s1.X is a name
		{ok, _} -> Bad({syntax, S});
		{error, {_, Mod, Msg}} ->
		    Bad({syntax, lists:flatten(Mod:format_error(Msg))})
	    end;
	{error, {_, Mod, Msg}, _} ->
	    Bad({syntax, lists:flatten(Mod:format_error(Msg))})
    end.

loc_text(Ln, F) -> lists:flatten(loc(Ln, F)).

%% A => B is !(A) || (B), the loosest of all, to the right: A => B => C is
%% A => (B => C). The language has no implication; a question needs one.
implies(S0) ->
    S = groups(S0, []),
    case split_top(S, 0, []) of
	none -> S;
	{A, B} -> "!(" ++ A ++ ") || (" ++ implies(B) ++ ")"
    end.

%% Every (...) with its inside rewritten first.
groups([$( | T], Acc) ->
    {In, Rest} = inside(T, 0, []),
    groups(Rest, lists:reverse("(" ++ implies(In) ++ ")", Acc));
groups([C | T], Acc) -> groups(T, [C | Acc]);
groups([], Acc) -> lists:reverse(Acc).

inside([$) | T], 0, Acc) -> {lists:reverse(Acc), T};
inside([$) | T], D, Acc) -> inside(T, D - 1, [$) | Acc]);
inside([$( | T], D, Acc) -> inside(T, D + 1, [$( | Acc]);
inside([C | T], D, Acc) -> inside(T, D, [C | Acc]);
inside([], _D, Acc) -> {lists:reverse(Acc), []}.

split_top("=>" ++ T, 0, Acc) -> {lists:reverse(Acc), T};
split_top([C | T], D, Acc) when C =:= $(; C =:= $[ -> split_top(T, D + 1, [C | Acc]);
split_top([C | T], D, Acc) when C =:= $); C =:= $] -> split_top(T, D - 1, [C | Acc]);
split_top([C | T], D, Acc) -> split_top(T, D, [C | Acc]);
split_top([], _D, _Acc) -> none.

%% X' is after(X): a name, s1.X, A[i], or a parenthesised expression, primed.
%% The language has no ', so it is the question's own, and written out here.
primes(S) ->
    case re:run(S, "'", [{capture, first, index}]) of
	nomatch -> S;
	{match, [{P, 1}]} ->
	    {Before, [$' | After]} = lists:split(P, S),
	    {Pre, Operand} = primed(lists:reverse(Before)),
	    primes(lists:reverse(Pre) ++ "after(" ++ Operand ++ ")" ++ After)
    end.

%% The operand before a ', from its end: {what is before it, it}.
primed(R = [$) | _]) -> close(R, 0, []);
primed(R = [$] | _]) ->
    {R1, Ix} = close(R, 0, []),
    {R2, Name} = word(R1, []),
    {R2, Name ++ Ix};
primed(R) -> word(R, []).

close([C | T], D, Acc) when C =:= $); C =:= $] -> close(T, D + 1, [C | Acc]);
close([C | T], 1, Acc) when C =:= $(; C =:= $[ -> {T, [C | Acc]};
close([C | T], D, Acc) when C =:= $(; C =:= $[ -> close(T, D - 1, [C | Acc]);
close([C | T], D, Acc) -> close(T, D, [C | Acc]);
close([], _D, Acc) -> {[], Acc}.

word([C | T], Acc) when C >= $a, C =< $z; C >= $A, C =< $Z; C >= $0, C =< $9;
			C =:= $_; C =:= $. -> word(T, [C | Acc]);
word(R, Acc) -> {R, Acc}.

add_const(Name, Expr, C) ->
    case const_of(Expr) of
	{ok, V} -> C#{consts := maps:put(Name, V, maps:get(consts, C))};
	none    -> C
    end.

%% A float constant: a literal, its Q16.16 bits. One an integer already
%% took is left alone.
add_fconst(Name, Expr, C) ->
    case {maps:is_key(Name, maps:get(consts, C)), flit(Expr)} of
	{false, {ok, Q}} ->
	    C#{fconsts => maps:put(Name, Q, maps:get(fconsts, C, #{}))};
	_ -> C
    end.

add_sig(Name, Kind, Res, Opts, Expr, C) when Kind =/= digital ->
    case proplists:get_value(type, Opts) of
	float ->
	    Sig = #{kind => Kind, width => 32, signed => true, float => true,
		    dir => proplists:get_value(dir, Opts, undefined), rest => 0,
		    init => case flit(Expr) of
				{ok, Q} -> Q;
				error -> case const_of(Expr) of
					     {ok, V} -> V * 65536;
					     none -> 0
					 end
			    end,
		    cinit => flit(Expr) =/= error orelse const_of(Expr) =/= none},
	    C#{sigs  := maps:put(Name, Sig, maps:get(sigs, C)),
	       order := maps:get(order, C) ++ [Name]};
	_ -> add_sig1(Name, Kind, Res, Opts, Expr, C)
    end;
add_sig(Name, Kind, Res, Opts, Expr, C) ->
    add_sig1(Name, Kind, Res, Opts, Expr, C).

add_sig1(Name, Kind, Res, Opts, Expr, C) ->
    Sig = #{kind   => Kind,
	    width  => width_of(Kind, Res),
	    signed => signed_of(Kind, Res, Opts),
	    dir    => proplists:get_value(dir, Opts, undefined),
	    rest   => case proplists:get_value(pull, Opts) of
			  pullup -> 1;
			  _      -> 0
		      end,
	    init   => case const_of(Expr) of {ok, V} -> V; none -> 0 end,
	    cinit  => const_of(Expr) =/= none},
    C#{sigs  := maps:put(Name, Sig, maps:get(sigs, C)),
       order := maps:get(order, C) ++ [Name]}.

assign({'=', _Ln, Target, Expr}, Ln, Guard, C) ->
    R = #{target => target_name(Target),
	  guard  => when_guard(Ln, Guard, C),
	  expr   => Expr,
	  states => gate(C),
	  scope  => maps:get(scope, C),
	  line   => Ln,
	  file   => imported(C)},
    C#{rules := maps:get(rules, C) ++ [R]};
assign(_Other, _Ln, _Guard, C) ->
    C.

%% The innermost #in, or all states.
gate(#{blocks := Bs, scope := S}) ->
    case [Ns || {in, Ns} <- Bs] of
	[Ns | _]       -> Ns;
	[] when S =:= "" -> all;
	[]             -> {S, ["INIT", "NORMAL"]}   % loose in an object
    end.

%% The guard with every #when around the rule in front of it, outermost first.
when_guard(Ln, Guard, #{blocks := Bs}) ->
    Ws = lists:reverse([X || {'when', X} <- Bs]),
    case Ws ++ [G || G <- [Guard], G =/= undefined, G =/= true] of
	[]      -> undefined;
	[G | T] -> lists:foldl(fun(X, Acc) -> {'&&', Ln, Acc, X} end, G, T)
    end.

%% The file a rule came from when it is not the one being translated, else
%% undefined.
imported(#{file := F, top := T}) when F =:= T -> undefined;
imported(#{file := F})                        -> F.

%% A line, as a reader finds it: a plain number in the translated file, and
%% file:number in one it imports.
loc(Ln, undefined) -> integer_to_list(Ln);
loc(Ln, File)      -> [filename:basename(File), ":", integer_to_list(Ln)].

%% The same, as part of a varp identifier: decls.csp line 28 is _decls_L28.
loc_id(Ln, undefined) -> "_L" ++ integer_to_list(Ln);
loc_id(Ln, File) ->
    Base = filename:basename(filename:rootname(File)),
    "_" ++ [case (C >= $a andalso C =< $z) orelse (C >= $A andalso C =< $Z)
		 orelse (C >= $0 andalso C =< $9) of
		true -> C; false -> $_ end || C <- Base]
	++ "_L" ++ integer_to_list(Ln).

%% `X' or `X.part' -- the latter is not modellable, and is kept as a tagged name
%% so the rule can be recognised and its target set free.
target_name({field, _, {'WORD', _, Name}})               -> Name;
target_name({field, _, {part, _, {'WORD', _, N}, {'WORD', _, P}}}) -> {part, N, P};
target_name({field, _, {part, _, {'WORD', _, N}, _P}})    -> {part, N};
target_name(Other)                                        -> {other, Other}.

const_of({'INT', _, S}) -> num_of(S);
const_of({'-', _, {'INT', _, S}}) ->
    case num_of(S) of
	{ok, V} -> {ok, -V};
	none    -> none
    end;
const_of(undefined)     -> none;
const_of(_)             -> none.

%% candyspeak writes hex as 0xFFFF (not 16#FFFF). varp takes 0x, 0b and octal
%% literally, so vexpr passes the text through -- but a #param has to become an
%% integer here.
num_of("0x" ++ H) -> safe_int(H, 16);
num_of("0X" ++ H) -> safe_int(H, 16);
num_of("0b" ++ B) -> safe_int(B, 2);
num_of("0B" ++ B) -> safe_int(B, 2);
num_of(S)         -> safe_int(S, 10).

safe_int(S, Base) ->
    try {ok, list_to_integer(S, Base)}
    catch _:_ -> none
    end.

%% #digital is one bit; the rest carry a declared width, and one without gets
%% 32, as the runtime does (`#variable X = 0' lists as `X:32 integer'). It used
%% to be 16 here, which left out every value the program can reach above that.
width_of(digital, _)              -> 1;
width_of(_, {'INT', _, S})        -> list_to_integer(S);
width_of(_, _)                    -> 32.

%% Signed as the runtime has it: `unsigned' or `integer' when written, else
%% the pins, the fields and a leaf with a width are unsigned -- bits -- and
%% only a leaf with no width at all is a signed 32 bit integer.
signed_of(_Kind, _Res, [{type, unsigned} | _]) -> false;
signed_of(_Kind, _Res, [{type, integer} | _])  -> true;
signed_of(Kind, Res, [_ | Opts])               -> signed_of(Kind, Res, Opts);
signed_of(digital, _Res, [])                   -> false;
signed_of(analog, _Res, [])                    -> false;
signed_of(field, _Res, [])                     -> false;
signed_of(_Kind, {'INT', _, _}, [])            -> false;
signed_of(_Kind, _Res, [])                     -> true.

%%% After the walk: work out which signals are WRITTEN, and which of those can
%%% be modelled at all.
finish(C000) ->
    C00 = faults(C000),
    C0 = timers(C00),
    Written = lists:usort([T || #{target := T} <- maps:get(rules, C0),
				is_list(T)]),
    %% A local a rule assigns is not a formula any more -- its value depends on
    %% where in the cycle it is read -- so it is not inlined, and reading it is
    %% not translated.
    C1 = C0#{locals := maps:without(Written, maps:get(locals, C0))},
    C = abstract_guards(C1),
    check_props(C),
    Rules = maps:get(rules, C),
    %% Only an untranslatable VALUE forces a target free -- we cannot say what
    %% it would be assigned. An untranslatable GUARD has been abstracted to a
    %% free boolean above, so the rule may or may not fire: more behaviour than
    %% the program has, which is the safe direction.
    Sigs = maps:get(sigs, C),
    Bad = lists:usort([T || #{target := T, expr := E} <- Rules, is_list(T),
			    maps:is_key(T, Sigs),
			    not storable(E, maps:get(T, Sigs), C)]),
    Edges = edges(Rules, Written, Sigs),
    Vedges = vedges(Rules, Written, Sigs),
    Cv = maps:merge(members(Written, C),
		    cvals(Written -- (Bad ++ Edges ++ Vedges), Rules, C)),
    C#{written => Written, free => Bad,
       edges => Edges, vedges => Vedges,
       cvals => Cv,
       bound => bound(Rules, Cv, C),
       skipped => [R || R = #{target := T} <- Rules, T =/= "State",
			not modelled_write(R, Sigs, C)]}.

%%% A variable that only ever holds one or two numbers: its initial value and
%%% every value a rule stores are constants. An `in' member an instance binds
%%% to a constant is one -- the declared value, then the bound one. One value
%%% is read as that number. With two, `X * E' and `X / E' become
%%% `X == A ? A * E : B * E', a multiplier by a constant in each branch where
%%% X * E would be a full one. X is still a state, so a trace shows it.
cvals(Ns, Rules, C) ->
    Sigs = maps:get(sigs, C),
    Faulted = [X || {X, _} <- maps:get(fmodes, C, [])],
    Timers = [T || {T, _, _} <- maps:get(timers, C)],
    maps:from_list(
      [{N, Vs} || N <- Ns, maps:is_key(N, Sigs),
		  not lists:member(N, Faulted), not lists:member(N, Timers),
		  Sig <- [maps:get(N, Sigs)],
		  Vs0 <- [[cval(E, Sig, C) || #{target := T, expr := E} <- Rules,
					       T =:= N]],
		  not lists:member(none, Vs0),
		  Vs <- [lists:usort([maps:get(init, Sig) | Vs0])],
		  length(Vs) =< 2]).

%% A member of an instance no rule writes, not the program's own, keeps
%% the number it is declared with: only the instance line or a rule could
%% change it. A #variable of the program's own no rule writes is the world's.
members(Written, C) ->
    Sigs = maps:get(sigs, C),
    Faulted = [X || {X, _} <- maps:get(fmodes, C, [])],
    maps:from_list(
      [{N, [V]} || N <- maps:get(order, C), not lists:member(N, Written),
		   not lists:member(N, Faulted),
		   lists:any(fun(I) -> lists:prefix(I ++ ".", N) end,
			     maps:get(insts, C)),
		   #{kind := variable, cinit := true, init := V} <- [maps:get(N, Sigs)]]).

%% The number a rule stores, as the variable holds it (Q16.16 raw for a float).
cval(E, Sig = #{float := true}, C) ->
    case frng(E, C) of
	{ok, {Q, Q}} -> in_range(Q, Sig);
	_ -> none
    end;
cval(E, Sig, C) ->
    case is_flt(E, C) of
	true -> none;
	false ->
	    case rng(E, C) of
		{ok, {V, V}} -> in_range(V, Sig);
		_ -> none
	    end
    end.

in_range(V, #{float := true}) when V >= ?I32_LO, V =< ?I32_HI -> V;
in_range(_, #{float := true}) -> none;
in_range(V, Sig) ->
    {Lo, Hi} = sig_range(Sig),
    case V >= Lo andalso V =< Hi of
	true -> V;
	false -> none
    end.

cvals_of(N, C) ->
    case maps:find(N, maps:get(bound, C, #{})) of
	{ok, {I, K}} when map_get(outside, C) =:= I -> [K];
	_ -> maps:get(N, maps:get(cvals, C, #{}), none)
    end.

%%% A member the instance line binds -- written by its INIT rule alone, with
%%% no guard -- holds the bound number whenever the instance is not in INIT:
%%% it starts in INIT, and every cycle there writes it. So a rule of the
%%% instance that runs outside INIT reads it as that number, {I, K} here, and
%%% only one that runs in INIT, or a property, sees the declared one too.
bound(Rules, Cvals, C) ->
    Sigs = maps:get(sigs, C),
    maps:from_list(
      [{N, {I, K}} || {N, [_, _]} <- maps:to_list(Cvals),
		      Ws <- [[R || R = #{target := T} <- Rules, T =:= N]],
		      [I] <- [lists:usort([gate_inst(R) || R <- Ws])],
		      I =/= none,
		      [K] <- [lists:usort([cval(E, maps:get(N, Sigs), C)
					   || #{expr := E} <- Ws])]]).

%% The instance whose INIT alone runs the rule, unguarded; else none.
gate_inst(#{states := {I, ["INIT"]}, guard := undefined}) -> I;
gate_inst(_R) -> none.

%% The rule's own reading: outside INIT of its instance, a bound member is
%% its number (see bound/2).
rc(#{states := {I, Ss}}, C) ->
    case lists:member("INIT", Ss) of
	true -> C;
	false -> C#{outside => I}
    end;
rc(_R, C) -> C.

%% A constant as varp reads it, of the variable's type.
cval_text(V, true) -> fdec(V);
cval_text(V, false) when V < 0 -> ["(", integer_to_list(V), ")"];
cval_text(V, false) -> integer_to_list(V).

%% X * E with X two-valued, as `X == A ? A * E : B * E'. Below the split the
%% operator is translated as usual C's `split' names the node so it is
%% not asked again, and its operands may split in turn.
split(N, [A, B], Mk, C) ->
    F = is_flt(field(N), C),
    ["((", cyc(N, C), " == ", cval_text(A, F), ") ? ",
     paren(vnum(Mk({cval, A, F}), C)), " : ",
     paren(vnum(Mk({cval, B, F}), C)), ")"].

%% The operator itself, once the split is decided.
vnum1(E, C) -> vnum(E, C#{split => E}).

%% The operand of * or / that holds two numbers, if any.
two_valued({field, _, {'WORD', _, N}}, C) ->
    case cvals_of(N, C) of
	[_, _] = Vs -> {ok, N, Vs};
	_ -> no
    end;
two_valued(_, _C) -> no.

modelled_write(#{target := T, expr := E}, _Sigs, C) when is_list(T),
							 T =/= "State" ->
    case is_inst_st(T, C) of
	true  -> translatable(E, C);
	false -> modelled_write1(T, E, C)
    end;
modelled_write(#{target := {part, T, "period"}}, _Sigs, C) -> dyn_period(T, C);
modelled_write(_R, _Sigs, _C) -> false.

modelled_write1(T, E, C) ->
    case {maps:find(T, maps:get(sigs, C)), timer(T, C)} of
	{{ok, Sig}, _}   -> storable(E, Sig, C);
	{error, {ok, _}} -> translatable(E, C);
	_                -> false
    end.

%% The timers whose period is a number -- a literal, a #define, a #param taken
%% at its value -- as [{Name, Period, On}]. Any other is not modelled, and
%% reading it is not translated.
%%
%% A rule writing `T.period' makes the period a state of its own, u_per_T
%% (periods: #{T => {Lo, Max}}, the declared one among them). The runtime
%% compares the time that has passed with the committed period in the next
%% input sweep and does not start the timer over: a running timer whose
%% period is cut below what has passed fires in the next cycle. A write that
%% does not translate, that may be negative or wider than the 28 bits the
%% period has, or that reads a written period, leaves the timer out -- not
%% modelled, as one with a period that is not a number.
timers(C) ->
    Ts = [{N, P, On} || {N, E, On} <- maps:get(timers, C),
			{ok, {P, P}} <- [rng(E, C)], P > 0],
    Ws = [{T, E} || #{target := {part, T, "period"}, expr := E}
			<- maps:get(rules, C)],
    Dyn = lists:usort([T || {T, _} <- Ws, lists:keymember(T, 1, Ts)]),
    C1 = C#{timers := Ts, periods => maps:from_list([{T, pending} || T <- Dyn])},
    Rs = [{T, [rng(E, C1) || {T1, E} <- Ws, T1 =:= T]} || T <- Dyn],
    Ok = [{T, Range} || {T, Range} <- Rs,
			lists:all(fun({ok, {Lo, Hi}}) -> Lo >= 0 andalso Hi < 1 bsl 28;
				     (error) -> false
				  end, Range)],
    Periods = maps:from_list(
		[{T, {lists:min([P | [Lo || {ok, {Lo, _}} <- Range]]),
		      lists:max([P | [Hi || {ok, {_, Hi}} <- Range]])}}
		 || {T, Range} <- Ok, {T1, P, _} <- Ts, T1 =:= T]),
    C#{timers := [X || X = {T, _, _} <- Ts,
		       not lists:member(T, Dyn) orelse maps:is_key(T, Periods)],
       periods => Periods}.

periods(C) -> maps:get(periods, C, #{}).

%% Is T's period written by a rule?
dyn_period(T, C) ->
    case maps:find(T, periods(C)) of
	{ok, {_, _}} -> true;
	_ -> false
    end.

%% The largest period T can have.
per_max(T, P, C) ->
    case maps:find(T, periods(C)) of
	{ok, {_, Max}} -> Max;
	_ -> P
    end.

%% T's period as the model reads it: the number, or u_per_T -- in a reach
%% the value before the cycle.
per_text(T, P, C) ->
    case {dyn_period(T, C), maps:get(cycle, C, false)} of
	{false, _} -> integer_to_list(P);
	{true, false} -> tname("per", T);
	{true, true} -> "u_p_" ++ tname("per", T)
    end.

timer(N, C) ->
    case lists:keyfind(N, 1, maps:get(timers, C)) of
	{N, P, On} -> {ok, {P, On}};
	false      -> error
    end.

%% A property must translate as written. Abstracting it the way a guard is
%% would make it a free guess, and an invariant over a guess proves nothing.
check_props(C) ->
    Ps = maps:get(props, C),
    [throw({varp_annotate, loc_text(L, F), K, {not_modelled, T, unmodelled(E, C)}})
     || #{kind := K, expr := E, line := L, file := F, text := T} <- Ps,
	not translatable(E, C)],
    [throw({varp_annotate, loc_text(L, F), K, {edge, T}})
     || #{kind := K, expr := E, line := L, file := F, text := T} <- Ps,
	K =/= "reach", K =/= "cycle", has_edge(E) orelse has_after(E)],
    [throw({varp_annotate, loc_text(L, F), K, more_than_one})
     || K0 <- ["reach", "eventually"],
	[_, #{kind := K, line := L, file := F} | _]
	    <- [[P || P = #{kind := K1} <- Ps, K1 =:= K0]]],
    ok.

%%% An EDGE PIN is a sensor some rule reads with rising() or falling(). The
%%% runtime keeps two halves of it: what the rules read, last cycle's value,
%%% and this cycle's sample, committed after the rules. An edge is between the
%%% two. In the model the half the rules read is `state', the sample is the
%%% input `<pin>_s', and next(pin) == pin_s. A pin is at rest at INIT: 1 with
%%% a pullup. (varp's next() takes a state only, and a pin is seen a step
%%% late either way, so the trace is the same as for any other input.)
edges(Rules, Written, Sigs) ->
    lists:usort([N || #{guard := G, expr := E} <- Rules,
		      N <- edge_args(G) ++ edge_args(E),
		      not lists:member(N, Written),
		      maps:is_key(N, Sigs)]).

%%% An EDGE VARIABLE is a variable a rule writes and some rule reads with
%%% rising() or falling(): its truth changed at the last commit, so the rules
%%% read the new value in the cycle the edge is seen. The model keeps last
%%% cycle's value as the state `u_e_<var>', equal to it at INIT (no edge
%%% there): next(u_e_X) == X, and rising(X) is u_e_X == 0 and X != 0.
vedges(Rules, Written, Sigs) ->
    lists:usort([N || #{guard := G, expr := E} <- Rules,
		      N <- edge_args(G) ++ edge_args(E),
		      lists:member(N, Written),
		      maps:is_key(N, Sigs)]).

prev(N) -> varp_name("u_e_" ++ N).

edge_args({call, _, {'WORD', _, F}, [{field, _, {'WORD', _, N}}]})
  when F =:= "rising"; F =:= "falling" -> [N];
edge_args(T) when is_tuple(T) -> edge_args(tuple_to_list(T));
edge_args(L) when is_list(L) -> lists:append([edge_args(X) || X <- L]);
edge_args(_) -> [].

sample(N) -> varp_name(N ++ "_s").

%% after(X) is what a cycle leaves; only a reach is about a cycle.
has_after({call, _, {'WORD', _, "after"}, _}) -> true;
has_after(T) when is_tuple(T) -> has_after(tuple_to_list(T));
has_after(L) when is_list(L) -> lists:any(fun has_after/1, L);
has_after(_) -> false.

%% rising(X) and falling(X) compare two cycles; a property sees one, a reach
%% the cycle between them.
has_edge({call, _, {'WORD', _, F}, _}) when F =:= "rising"; F =:= "falling" ->
    true;
has_edge(T) when is_tuple(T) -> has_edge(tuple_to_list(T));
has_edge(L) when is_list(L) -> lists:any(fun has_edge/1, L);
has_edge(_) -> false.

%% The names in E the model has nothing for: a timer, a local some rule
%% writes, a typo.
unmodelled(E, C) ->
    lists:usort([N || N <- names_in(E),
		      not (maps:is_key(N, maps:get(sigs, C)) orelse
			   maps:is_key(N, maps:get(consts, C)) orelse
			   maps:is_key(N, maps:get(locals, C)) orelse
			   maps:is_key(N, maps:get(bufs, C)) orelse
			   timer(N, C) =/= error orelse is_inst_st(N, C) orelse
			   lists:member(N, maps:get(states, C)) orelse
			   is_builtin_state(N) orelse N =:= "State")]).

%% A value can be stored when it translates and wraps into the target.
storable(E, #{float := true}, C) -> frng(E, C) =/= error;
storable(E, _Sig, C) -> rng(E, C) =/= error.

%%% Replace what we cannot translate in a guard -- timeout(), a part, a call, a hole --
%%% with a fresh free input. The transition then becomes POSSIBLE rather than
%%% determined, which is the standard abstraction and keeps a proof sound: the
%%% model can do everything the program can, and more.
%%%
%%% Only the part that cannot be read is replaced, down through && || and !:
%%% `Measuring && elapsed(Overload) >= MaxTime' keeps `Measuring' and frees
%%% the comparison. Freeing the whole guard let the rule fire with Measuring
%%% off, which the program never does, and every trace through it was a trace
%%% of something else.
%%%
%%% One choice per rule, shared by its assignments: the rule fires whole or not
%%% at all. A rule with three assignments is three entries here, and a choice
%%% each let the model set ErrCurr and leave IsOn standing.
abstract_guards(C) ->
    {Rules, Abs} =
	lists:mapfoldl(
	  fun(R = #{guard := G, line := Ln, file := F0, scope := S}, Acc) ->
		  F = {F0, S},
		  case (G =:= undefined) orelse translatable(G, C) of
		      true  -> {R, Acc};
		      false ->
			  {G1, {_, Acc1}} = abstract(G, Ln, F, C, {0, Acc}),
			  {R#{guard := G1}, Acc1}
		  end
	  end, [], maps:get(rules, C)),
    C#{rules := Rules, abstract => [{N, Ln} || {_Key, N, Ln} <- Abs]}.

%% {Leaf index in the guard, [{Key, Name, Line}]}. The key is where the leaf
%% is -- file, line, index -- so the same rule's next entry finds the name the
%% first one was given.
abstract(G = {Op, L, A, B}, Ln, F, C, Acc) when ?IS_LOGIC(Op) ->
    case translatable(G, C) of
	true -> {G, skip(G, Acc)};
	false ->
	    {A1, Acc1} = abstract(A, Ln, F, C, Acc),
	    {B1, Acc2} = abstract(B, Ln, F, C, Acc1),
	    {{Op, L, A1, B1}, Acc2}
    end;
abstract(G = {'!', L, A}, Ln, F, C, Acc) ->
    case translatable(G, C) of
	true -> {G, skip(G, Acc)};
	false ->
	    {A1, Acc1} = abstract(A, Ln, F, C, Acc),
	    {{'!', L, A1}, Acc1}
    end;
abstract(G, Ln, F, C, {I, Abs}) ->
    case translatable(G, C) of
	true -> {G, {I + 1, Abs}};
	false ->
	    Key = {F, Ln, I},
	    case lists:keyfind(Key, 1, Abs) of
		{Key, Name, _} -> {{abstracted, Name, G}, {I + 1, Abs}};
		false ->
		    Name = "u_free" ++ integer_to_list(length(Abs)) ++
			loc_id(Ln, element(1, F)),
		    {{abstracted, Name, G}, {I + 1, Abs ++ [{Key, Name, Ln}]}}
	    end
    end.

%% A translatable subtree still counts its leaves, so the index of a leaf
%% after it is the same in every entry of the rule.
skip({Op, _, A, B}, Acc) when ?IS_LOGIC(Op) -> skip(B, skip(A, Acc));
skip({'!', _, A}, Acc) -> skip(A, Acc);
skip(_, {I, Abs}) -> {I + 1, Abs}.

translatable(undefined, _C) -> true;
translatable(E, C) -> rng(E, C) =/= error.

%%% ------------------------------------------------------- value intervals
%%%
%%% {ok, {Lo, Hi}}: every value the expression can have, from the declared
%%% widths -- or `error' when it cannot be translated at all. One walk answers
%%% both, so "translatable" and "has a known range" cannot drift apart.
%%% A float value has none: it is Q16.16, see frng/2, and only a comparison
%%% or trunc() / round() of one is an integer.
rng(E, C) ->
    case is_flt(E, C) of
	true -> error;
	false -> rng0(E, C)
    end.


rng0({abstracted, _N, _G}, _C) -> {ok, {0, 1}};
rng0({cval, V, false}, _C) -> {ok, {V, V}};
rng0({card, _Q, _N, Es}, C) ->
    case lists:all(fun(E) -> rng(E, C) =/= error end, Es) of
	true  -> {ok, {0, 1}};
	false -> error
    end;
rng0({'INT', _, S}, _C) ->
    case num_of(S) of
	{ok, V} -> {ok, {V, V}};
	none    -> error
    end;
rng0({field, _, {'WORD', _, N}}, C) ->
    Sigs = maps:get(sigs, C),
    Consts = maps:get(consts, C),
    Locals = maps:get(locals, C),
    if
	is_map_key(N, Sigs)   ->
	    case cvals_of(N, C) of
		none -> {ok, sig_range(maps:get(N, Sigs))};
		Vs -> {ok, {hd(Vs), lists:last(Vs)}}
	    end;
	is_map_key(N, Consts) -> V = maps:get(N, Consts), {ok, {V, V}};
	is_map_key(N, Locals) -> local_rng(N, C);
	is_map_key(N, map_get(fields, C)) ->
	    {ok, field_range(maps:get(N, map_get(fields, C)))};
	true ->
	    case lists:member(N, maps:get(states, C)) orelse
		is_builtin_state(N) orelse N =:= "State" of
		true  -> {ok, {0, (1 bsl state_bits(C)) - 1}};
		false ->
		    case is_inst_st(N, C) of
			true  -> {ok, {0, (1 bsl state_bits(C)) - 1}};
			false -> both(timer(N, C), {ok, 0}, fun(_, _) -> {0, 1} end)
		    end
	    end
    end;
rng0({field, _, {part, _, {'WORD', _, T}, {'WORD', _, "period"}}}, C) ->
    case maps:find(T, periods(C)) of
	{ok, pending} -> error;               % see timers/1
	{ok, Range} -> {ok, Range};
	error -> both(timer(T, C), {ok, 0}, fun({P, _}, _) -> {P, P} end)
    end;
rng0({field, _, {part, _, {'WORD', _, T}, {'WORD', _, "fired"}}}, C) ->
    both(timer(T, C), {ok, 0}, fun(_, _) -> {0, 1} end);
rng0({call, _, {'WORD', _, "timeout"}, [{field, _, {'WORD', _, T}}]}, C) ->
    both(timer(T, C), {ok, 0}, fun(_, _) -> {0, 1} end);
rng0({call, _, {'WORD', _, "elapsed"}, [{field, _, {'WORD', _, T}}]}, C) ->
    both(timer(T, C), {ok, 0}, fun({P, _}, _) -> {0, P} end);
rng0({call, _, {'WORD', _, "after"}, [E]}, C) -> rng(E, C);
rng0({call, _, {'WORD', _, F}, [{field, _, {'WORD', _, N}}]}, C)
  when F =:= "rising"; F =:= "falling" ->
    case maps:find(N, maps:get(sigs, C)) of
	{ok, #{kind := digital}} -> {ok, {0, 1}};
	{ok, #{kind := variable}} -> {ok, {0, 1}};
	_ -> error
    end;
rng0({field, _, {index, _, {'WORD', _, B}, Ix}}, C) ->
    case is_map_key(B, maps:get(bufs, C)) andalso rng(Ix, C) of
	{ok, _} -> {ok, {0, 255}};
	_       -> error
    end;
rng0({field, _, {part, _, {'WORD', _, B}, {'WORD', _, "rx"}}}, C) ->
    case is_map_key(B, maps:get(bufs, C)) of
	true  -> {ok, {0, 1}};
	false -> error
    end;
rng0({'!', _, M}, C) ->
    both(rng(M, C), {ok, {0, 0}}, fun(_, _) -> {0, 1} end);
rng0({'-', _, M}, C) ->
    both(rng(M, C), {ok, {0, 0}}, fun({Lo, Hi}, _) -> {-Hi, -Lo} end);
%% ~X is -X - 1 in two's complement, the runtime's 32 bits, while X is signed
rng0({'~', _, M}, C) ->
    case rng(M, C) of
	{ok, {Lo, Hi}} when Lo >= -(?U32 div 2), Hi < ?U32 div 2 -> {ok, {-Hi - 1, -Lo - 1}};
	_ -> error
    end;
rng0({Op, _, L = {call, _, {'WORD', _, "progress"}, _}, R}, C) when ?IS_CMP(Op) ->
    case progress_cmp(L, R, C) of
	{ok, _} -> {ok, {0, 1}};
	error -> error
    end;
rng0({Op, _, L, R = {call, _, {'WORD', _, "progress"}, _}}, C) when ?IS_CMP(Op) ->
    case progress_cmp(R, L, C) of
	{ok, _} -> {ok, {0, 1}};
	error -> error
    end;
rng0({Op, _, L, R}, C) when ?IS_CMP(Op) ->
    case is_flt(L, C) orelse is_flt(R, C) of
	true ->
	    case {frng(L, C), frng(R, C)} of
		{{ok, _}, {ok, _}} -> {ok, {0, 1}};
		_ -> error
	    end;
	false -> both(rng(L, C), rng(R, C), fun(_, _) -> {0, 1} end)
    end;
rng0({call, _, {'WORD', _, F}, [E]}, C) when F =:= "trunc"; F =:= "round" ->
    case is_flt(E, C) of
	false -> rng(E, C);
	true ->
	    case frng(E, C) of
		{ok, R} ->
		    {Lo, Hi} = fclamp(R),
		    {ok, {floor_div(Lo, 65536), -floor_div(-Hi, 65536)}};
		error -> error
	    end
    end;
rng0({call, _, {'WORD', _, "sign"}, [E]}, C) ->
    case {is_flt(E, C), rng(E, C), frng(E, C)} of
	{false, {ok, _}, _} -> {ok, {-1, 1}};
	{true, _, {ok, _}} -> {ok, {-1, 1}};
	_ -> error
    end;
rng0({call, _, {'WORD', _, F}, As}, C) when F =:= "min"; F =:= "max";
					    F =:= "abs"; F =:= "clip" ->
    case nfun_arity(F) =:= length(As) of
	true ->
	    Rs = [rng(A, C) || A <- As],
	    case lists:member(error, Rs) of
		false -> {ok, nfun_rng(F, [R || {ok, R} <- Rs])};
		true -> error
	    end;
	false -> error
    end;
rng0({Op, _, L, R}, C) when ?IS_LOGIC(Op) ->
    both(rng(L, C), rng(R, C), fun(_, _) -> {0, 1} end);
rng0({'+', _, L, R}, C) ->
    both(rng(L, C), rng(R, C), fun({A, B}, {X, Y}) -> {A + X, B + Y} end);
rng0({'-', _, L, R}, C) ->
    both(rng(L, C), rng(R, C), fun({A, B}, {X, Y}) -> {A - Y, B - X} end);
rng0({'*', _, L, R}, C) ->
    both(rng(L, C), rng(R, C),
	 fun({A, B}, {X, Y}) ->
		 Ps = [A * X, A * Y, B * X, B * Y],
		 {lists:min(Ps), lists:max(Ps)}
	 end);
%% varp's `%' takes unsigned operands only (a signed one is a function_clause
%% in varp_arith:reminder), and C's sign rules would have to be spelled out --
%% so both sides must be non-negative, and the divisor never zero.
%% A signed one is made unsigned by hand, C's way: the sign is the dividend's
%% (vmod/4), `Pos % 100' on a Pos that may be -20.
rng0({'%', _, L, R}, C) ->
    case {rng(L, C), rng(R, C)} of
	{{ok, {A, B}}, {ok, {X, Y}}} when X > 0, A >= -(?U32 div 2), B < ?U32 ->
	    {ok, {max(min(A, 0), 1 - Y), max(0, min(B, Y - 1))}};
	_ -> error
    end;
%% Bitwise on 32 bit two's complement, as the runtime computes it. vbits/5
%% makes a possibly negative operand unsigned first, which needs it in range.
%% A shift by a constant, of a value that cannot be negative, into 31 bits:
%% there `<<' is `*' and `>>' is the same logical or arithmetic, so varp's own
%% shifts say what the runtime does. One that goes past them is the runtime's
%% 32 bit word: the bits that fall off are masked away first (vnum/2), `Code =
%% (Code << 8) | Key' on a #variable Code:32. Read unsigned when the operand
%% reaches past 2^31 -- only an unsigned 32 bit one can, and one unsigned
%% operand makes the operation unsigned -- else signed. Anything else is not
%% translated.
rng0({Op, _, L, R}, C) when Op =:= '<<'; Op =:= '>>' ->
    case {rng(L, C), rng(R, C)} of
	{{ok, {A, B}}, {ok, {K, K}}} when A >= 0, K >= 0, K =< 31 ->
	    case Op of
		'<<' when (B bsl K) < 1 bsl 31 -> {ok, {A bsl K, B bsl K}};
		'<<' when B >= 1 bsl 31, B < ?U32 -> {ok, {0, ?U32 - 1}};
		'<<' when B < ?U32 -> {ok, {-(?U32 div 2), ?U32 div 2 - 1}};
		'<<' -> error;
		'>>' -> {ok, {A bsr K, B bsr K}}
	    end;
	%% By a variable that can only be a few amounts, `1 << Floor' on a
	%% Floor:3: one shift by a constant per amount (vnum/2), so it is
	%% translated when every one of them is.
	{{ok, {A, B}}, {ok, {K0, K1}}} when A >= 0, K0 >= 0, K1 =< 31,
					    K1 - K0 < 32 ->
	    case Op of
		'<<' when (B bsl K1) < 1 bsl 31 -> {ok, {A bsl K0, B bsl K1}};
		'<<' -> error;
		'>>' -> {ok, {A bsr K1, B bsr K0}}
	    end;
	_ -> error
    end;
rng0({Op, _, L, R}, C) when ?IS_BITS(Op) ->
    case {rng(L, C), rng(R, C)} of
	{{ok, {A, B} = RL}, {ok, {X, Y} = RR}}
	  when A >= -(?U32 div 2), X >= -(?U32 div 2), B < ?U32, Y < ?U32 ->
	    {ok, bits_range(Op, RL, RR)};
	_ -> error
    end;
rng0(_Other, _C) ->
    error.                            % calls, parts, arrays, ranges, floats

both({ok, A}, {ok, B}, F) -> {ok, F(A, B)};
both(_, _, _)             -> error.

bits_range(Op, {A, B}, {X, Y}) when A >= 0, X >= 0 ->
    case Op of
	'&' -> {0, min(B, Y)};
	_   -> {0, (1 bsl bit_len(max(B, Y))) - 1}
    end;
bits_range('&', {A, B}, _) when A >= 0 -> {0, B};
bits_range('&', _, {X, Y}) when X >= 0 -> {0, Y};
bits_range(_Op, _, _) -> {-(?U32 div 2), ?U32 div 2 - 1}.

bit_len(0) -> 0;
bit_len(N) -> 1 + bit_len(N bsr 1).

sig_range(#{width := W, signed := true})  -> {-(1 bsl (W - 1)), (1 bsl (W - 1)) - 1};
sig_range(#{width := W, signed := false}) -> {0, (1 bsl W) - 1}.

%% A local reads as what was STORED, so its range is its declared one unless
%% the formula fits inside that. A local that reads itself (it gets its own
%% slot, so it means last cycle's value) is not a formula and not translated.
local_rng(N, C) ->
    Seen = maps:get(seen, C, []),
    case lists:member(N, Seen) of
	true -> error;
	false ->
	    L = maps:get(N, maps:get(locals, C)),
	    case rng(maps:get(expr, L), C#{seen => [N | Seen]}) of
		{ok, R} ->
		    case fits(R, L) of
			true  -> {ok, R};
			false -> {ok, sig_range(L)}       % stored, so wrapped
		    end;
		error -> error
	    end
    end.

fits({Lo, Hi}, Sig) ->
    {TLo, THi} = sig_range(Sig),
    Lo >= TLo andalso Hi =< THi.

%% progress(T) against a constant N/D. It is elapsed(T) / period -- a timer
%% that is not running has run its period, and progress 1 -- so the
%% comparison is D * elapsed(T) against N * period, in integers. That is
%% EXACT in both builds when D is a power of two and period * D =< 65536
%% for every period the timer can have: two different quotients e/p and N/D
%% are then at least 1/(p*D) >= 2^-16 apart, more than Q16.16's truncation
%% (floor(e*65536/p)) or IEEE's rounding can move one, and N/D itself is
%% exact in both. Below 32768 ms, too, or Q16.16's e << 16 wraps; and a
%% period of 0 divides by zero. Anything else is not translated.
progress_cmp({call, _, _, [{field, _, {'WORD', _, T}}]}, K, C) ->
    case {timer(T, C), frac(K)} of
	{{ok, {P, _}}, {ok, {N, D}}} ->
	    Lo = case maps:find(T, periods(C)) of
		     {ok, {L, _}} -> L;
		     _ -> P
		 end,
	    Max = per_max(T, P, C),
	    case Lo >= 1 andalso Max < 32768 andalso Max * D =< 65536 andalso
		D band (D - 1) =:= 0 of
		true -> {ok, {T, P, N, D}};
		false -> error
	    end;
	_ -> error
    end;
progress_cmp(_, _, _) -> error.

%% A literal as N/D in lowest terms: 1, 0.75, -0.5.
frac({'-', _, X}) ->
    case frac(X) of
	{ok, {N, D}} -> {ok, {-N, D}};
	error -> error
    end;
frac({'INT', _, S}) ->
    case num_of(S) of
	{ok, V} -> {ok, {V, 1}};
	none -> error
    end;
frac({'FLT', _, S}) ->
    case re:run(S, "^(-?)([0-9]*)\\.([0-9]*)$", [{capture, all_but_first, list}]) of
	{match, [Sg, I, F]} when I =/= "" orelse F =/= "" ->
	    D0 = pow10(length(F)),
	    N0 = list_to_integer("0" ++ I) * D0 + list_to_integer("0" ++ F),
	    G = gcd(N0, D0),
	    {ok, {case Sg of "-" -> -1; _ -> 1 end * (N0 div G), D0 div G}};
	_ -> error
    end;
frac(_) -> error.

pow10(0) -> 1;
pow10(K) -> 10 * pow10(K - 1).

gcd(A, 0) -> A;
gcd(A, B) -> gcd(B, A rem B).

%% Is the expression SIGNED in varp's typing? A subtraction or a signed vector
%% anywhere in it makes it so, whatever its value -- and varp's `%' refuses
%% that.
vsigned({'INT', _, _}, _C) -> false;
vsigned({field, _, {'WORD', _, N}}, C) ->
    case maps:find(N, maps:get(sigs, C)) of
	{ok, #{signed := S}} -> S;
	error ->
	    case maps:find(N, maps:get(locals, C)) of
		{ok, L} -> maps:get(signed, L) orelse
			       vsigned(maps:get(expr, L), C);
		error -> false
	    end
    end;
vsigned({field, _, _}, _C) -> false;
vsigned({'-', _, _}, _C) -> true;
vsigned({'-', _, _, _}, _C) -> true;
vsigned({Op, _, _, _}, _C) when ?IS_CMP(Op); ?IS_LOGIC(Op) -> false;
vsigned({_Op, _, L, R}, C) -> vsigned(L, C) orelse vsigned(R, C);
vsigned(_, _C) -> false.

is_builtin_state(N) -> lists:member(N, ["INIT", "NORMAL", "FAILSAFE"]).

%%% ------------------------------------------------------------------- emit

emit(In, C, _Opts) ->
    Name = varp_name(filename:basename(filename:rootname(In))),
    [header(In, C),
     consts(C),
     "\nsystem ", Name, " {\n",
     decls(C),
     timer_defs(C),
     local_defs(C),
     "\n", init_item(C),
     "\n", transitions(C),
     fault_block(C),
     "\n", properties(C),
     "}\n",
     footer(C)].

%% The invariant first: varp's default property is the first one. Each
%% annotation's source line follows it, so a counterexample can be read back.
%% A reach is about a cycle (see the top), and brings what it needs to say
%% one: the shadows its text names.
properties(C) ->
    Ps = maps:get(props, C),
    Cy = C#{cycle => true},
    Reach = fun(E) -> lists:flatten(["u_seen == 1 and ",
				     paren(vexpr(E, Cy, bool))])
	    end,
    Every = fun(E) -> lists:flatten(["u_seen == 0 or ",
				     paren(vexpr(E, Cy, bool))])
	    end,
    Note = fun(#{file := "goal", text := T}) ->     % asked, see model/2
		   ["// goal: ", T, "\n"];
	      (#{file := "assume", text := T}) ->   % asked to hold in every cycle
		   ["// every cycle: ", T, "\n"];
	      (#{line := L, file := F, text := T}) ->
		   ["// line ", loc(L, F), ": ", T, "\n"]
	   end,
    Prop = fun("reach", P = #{expr := E}) ->
		   ["    reach     ", Reach(E), ";   ", Note(P)];
	      ("cycle", P = #{expr := E}) ->
		   ["    assume    ", Every(E), ";   ", Note(P)];
	      (K, P = #{expr := E}) ->
		   ["    ", K, lists:duplicate(10 - length(K), $\s),
		    vexpr(E, C, bool), ";   ", Note(P)]
	   end,
    Shadows = cycle_defs(lists:append([Reach(E) || #{kind := K, expr := E} <- Ps,
						    K =:= "reach" orelse
							K =:= "cycle"]),
			 C),
    ["    // FAILSAFE is absorbing in the runtime (csp.h: no rule may leave\n"
     "    // it, only a reset), so reaching it once is reaching it for ever --\n"
     "    // this is a safety property in the strict sense.\n"
     "    invariant St != FAILSAFE",
     case [P || P = #{kind := "invariant"} <- Ps] of
	 [] -> ";\n";
	 Is -> ["\n",
		lists:join("\n", [["        and (", vexpr(E, C, bool), ")"]
				  || #{expr := E} <- Is]),
		";\n",
		[["    ", Note(P)] || P <- Is]]
     end,
     lemmas(C),
     [Prop(K, P) || K <- ["assume", "cycle", "reach", "eventually"],
		    P = #{kind := K1} <- Ps, K1 =:= K],
     Shadows].

%%% LEMMAS: what the rules alone say a state can hold. A state every rule
%%% writes a constant to holds one of those or its first value, in every
%%% step that can be reached -- true by induction over the rules, so it is
%%% an `assume' that removes nothing a run can do. What it removes is the
%%% states no run reaches, and k-induction starts from any state: without
%%% it `State == Night && KitchenLight' (no rule lights the kitchen) began in
%%% a made-up Home with the light on and never closed.
lemmas(C) ->
    Rules = maps:get(rules, C),
    Vals = fun(T) -> [lemma_val(T, E, C) || #{target := T1, expr := E} <- Rules,
					    T1 =:= T]
	   end,
    Sigs = maps:get(sigs, C),
    Vs = [{varp_name(N), [maps:get(init, maps:get(N, Sigs)) | Vals(N)]}
	  || N <- maps:get(order, C), lists:member(N, maps:get(written, C)),
	     not lists:member(N, maps:get(free, C)),
	     not maps:get(float, maps:get(N, Sigs), false)],
    %% a State starts in INIT and falls through to NORMAL -- unless a rule of
    %% INIT that always fires moves it elsewhere, and then NORMAL is a state
    %% only a rule writing it reaches (k-induction started in it otherwise:
    %% NORMAL runs none of the program's #in blocks)
    Away = fun(T) -> lists:any(fun(#{target := T1, guard := undefined,
				     states := ["INIT"]}) -> T1 =:= T;
				  (#{target := T1, guard := undefined,
				     states := {_, ["INIT"]}}) -> T1 =:= T;
				  (_) -> false
			       end, Rules)
	   end,
    First = fun(T) -> case Away(T) of true -> [0]; false -> [0, 1] end end,
    Ss = [{"St", First("State") ++ Vals("State")} |
	  [{inst_st(I), First(I ++ ".State") ++ Vals(I ++ ".State")}
	   || I <- maps:get(insts, C)]],
    %% one that allows every value of its width says nothing
    Sb = state_bits(C),
    Width = maps:from_list([{varp_name(N), maps:get(width, S)}
			    || {N, S} <- maps:to_list(Sigs)]),
    Ls = [{V, U} || {V, Xs} <- Ss ++ Vs, not lists:member(none, Xs),
		    U <- [lists:usort(Xs)],
		    length(U) < 1 bsl maps:get(V, Width, Sb)],
    case Ls of
	[] -> "";
	_ -> ["    // lemmas: a state the rules write only constants to holds one\n",
	      [["    assume ", lists:join(" or ", [[V, " == ", integer_to_list(X)]
						|| X <- Xs]), ";\n"]
	       || {V, Xs} <- Ls]]
    end.

%% The constant a rule writes, a state's number for a State, or none.
lemma_val(T, {field, _, {'WORD', _, N}}, C) when T =:= "State";
						 T =/= "State" ->
    case {lists:suffix("State", T), is_builtin_state(N),
	  lists:keyfind(N, 1, number_states(C))} of
	{true, true, _} -> length(lists:takewhile(fun(B) -> B =/= N end,
						  ["INIT", "NORMAL", "FAILSAFE"]));
	{true, _, {N, V}} -> V;
	_ -> lemma_const({field, 0, {'WORD', 0, N}}, C)
    end;
lemma_val(_T, E, C) -> lemma_const(E, C).

lemma_const(E, C) ->
    case rng(E, C) of
	{ok, {V, V}} -> V;
	_ -> none
    end.

%% What a reach's text names of the cycle before it: u_p_X, X before the
%% cycle, and u_q_I, the input's last sample, which takes a mirror u_m_I of
%% the sample as a state -- in `next' an input is the step after's.
cycle_defs("", _C) -> "";
cycle_defs(Text, C) ->
    Got = fun(Pre) ->
		  lists:usort([N || [N] <- case re:run(Text, Pre ++ "([A-Za-z0-9_]+)",
						       [global, {capture,
								 all_but_first, list}]) of
					      {match, Ms} -> Ms;
					      nomatch -> []
					  end])
	  end,
    Types = cycle_types(C),
    Ty = fun(N) -> maps:get(N, Types) end,
    Ps = Got("u_p_"),
    Qs = Got("u_q_"),
    Rest = maps:from_list([{varp_name(N), maps:get(rest, S)}
			   || {N, S} <- maps:to_list(maps:get(sigs, C))]),
    ["\n    // the cycle a reach is about: a cycle has run, and what it read\n"
     "    state u_seen:1;\n"
     "    init  u_seen == 0;\n"
     "    next  next(u_seen) == 1;\n",
     [["    state u_p_", N, ":", Ty(N), ";\n"
       "    next  next(u_p_", N, ") == ", N, ";\n"] || N <- Ps],
     %% the sample before the first cycle is the pin at rest
     [["    state u_m_", N, ":", Ty(N), ", u_q_", N, ":", Ty(N), ";\n"
       "    init  u_m_", N, " == ", integer_to_list(maps:get(N, Rest, 0)), ";\n"
       "    assume u_m_", N, " == ", N, ";\n"
       "    next  next(u_q_", N, ") == u_m_", N, ";\n"] || N <- Qs]].

%% The varp names a shadow can be of, and their types.
cycle_types(C) ->
    Sigs = maps:get(sigs, C),
    Sb = integer_to_list(state_bits(C)),
    maps:from_list(
      [{"St", Sb}] ++
      [{inst_st(I), Sb} || I <- maps:get(insts, C)] ++
      [{varp_name(N), decl_type(S)} || {N, S} <- maps:to_list(Sigs)] ++
      lists:append([[{tname("run", T), "1"},
		     {tname("el", T), integer_to_list(bits(per_max(T, P, C)))},
		     {tname("per", T), integer_to_list(bits(per_max(T, P, C)))}]
		    || {T, P, _} <- maps:get(timers, C)])).

%% A name as a cycle reads it: a state's value before the cycle, an input's
%% sample. Outside a reach, the name.
cyc("St", C) ->                         % a name of ours, no varp_name
    case maps:get(cycle, C, false) of
	true  -> "u_p_St";
	false -> "St"
    end;
cyc(N, C) ->
    case maps:get(cycle, C, false) andalso is_cycle_state(N, C) of
	true  -> "u_p_" ++ varp_name(N);
	false -> varp_name(N)
    end.

%% What the model keeps from step to step: what rules write (and can be
%% modelled), an edge pin's read half, a State. A #param frozen in the run
%% is the same before and after.
is_cycle_state("St", _C) -> true;
is_cycle_state(N, C) ->
    (lists:member(N, maps:get(written, C)) andalso
     not lists:member(N, maps:get(free, C)))
	orelse lists:member(N, maps:get(edges, C, []))
	orelse is_inst_st(N, C).

%% A timer's macro, or in a reach its text over the state before the cycle.
tmac(Kind, T, C) ->
    case maps:get(cycle, C, false) of
	false -> [tname(Kind, T), "()"];
	true ->
	    {ok, {P0, _}} = timer(T, C),
	    P = per_text(T, P0, C),
	    Run = "u_p_" ++ tname("run", T),
	    Sum = ["u_p_", tname("el", T), " + u_dt"],
	    Fire = ["((", Run, " == 1) and (", Sum, " >= ", P, "))"],
	    case Kind of
		"fire" -> Fire;
		"on" -> ["((", Run, " == 1) and not ", Fire, ")"];
		"elapsed" -> ["((", Sum, " >= ", P, ") ? ", P, " : (", Sum, "))"]
	    end
    end.

%% varp keywords are not available as a system name, and examples/state.csp is
%% exactly that case -- `system state {' does not parse.
varp_name(S) ->
    Clean = [case C of $- -> $_; $. -> $_; $[ -> $_; _ -> C end
	     || C <- S, C =/= $]],
    case lists:member(Clean, keywords()) of
	true  -> "m_" ++ Clean;
	false -> Clean
    end.

keywords() ->
    ["system", "state", "input", "init", "next", "invariant", "reach",
     "eventually", "assume", "send", "recv", "channel", "instance",
     "declare", "define", "circuit", "import", "in", "out", "return",
     "not", "and", "or", "xor", "implies", "imp", "equ", "min", "max",
     "St"].                            % ours: the state variable

header(In, C) ->
    ["// Generated from ", filename:basename(In), " by candyspeak_varp.\n"
     "// DO NOT EDIT -- regenerate.\n"
     "//\n"
     "//     varp bmc --induction <this file>     // prove it\n"
     "//     varp bmc <this file>                 // or get a trace\n"
     "//\n"
     "// FIRST check the model has transitions at all. An inconsistent `next'\n"
     "// has none, so everything is unreachable and a proof says nothing:\n"
     "//\n"
     "//     // drop the `invariant' line, append this, run `varp sat bj'\n"
     "//     ", varp_name(filename:basename(filename:rootname(In))),
     "_init(0) and ", varp_name(filename:basename(filename:rootname(In))),
     "_next(1)\n"
     "//\n"
     "// must answer `% 1'.\n//\n",
     free_note(C),
     world_note(C),
     "// States: ", state_note(C), "\n"].

world_note(#{sim := undefined}) -> "";
world_note(#{sim := Sim}) ->
    ["// WORLD: ", filename:basename(Sim), " runs beside the program, and the inputs\n"
     "// it writes follow it. A proof holds in THAT world: the simulation is an\n"
     "// assumption. Prove safety without it; progress may need it.\n",
     scripted_note(Sim)].

%% set_fault/clear_fault in the simulation break an input at run time. They
%% are not in the model -- a fault varp knows is `#annotate varp X mode' -- so
%% the proof is in a world where they never happen, and the header says so.
scripted_note(Sim) ->
    case file:read_file(Sim) of
	{ok, Bin} ->
	    Ls0 = string:split(unicode:characters_to_list(Bin), "\n", all),
	    Ls = [{N, L} || {N, L} <- lists:zip(lists:seq(1, length(Ls0)), Ls0),
			    scripted(L)],
	    case Ls of
		[] -> "";
		_ -> ["// NOT IN THE MODEL, so never happening in it -- a fault varp\n"
		      "// can take is `#annotate varp X mode':\n",
		      [["//   ", filename:basename(Sim), ":", integer_to_list(N), ": ",
			string:trim(L), "\n"] || {N, L} <- Ls]]
	    end;
	_ -> ""
    end.

scripted(L) ->
    T = string:trim(L, leading),
    not lists:prefix("//", T) andalso
	(string:find(T, "set_fault(") =/= nomatch orelse
	 string:find(T, "clear_fault(") =/= nomatch).

free_note(C) ->
    case maps:get(free, C) of
	[] -> "";
	Fs -> ["// FREE (input, not state): ", lists:join(", ", Fs), "\n"
	       "// Each is written by a rule this translator cannot model --\n"
	       "// a part, a call, an array, a hole (_). Left free the model has MORE\n"
	       "// behaviour than the program, so a PROOF still holds while a\n"
	       "// counterexample may be spurious. Read one against the source.\n"]
    end.

state_note(C) ->
    lists:join(", ",
	       ["INIT=0", "NORMAL=1", "FAILSAFE=2" |
		[[N, "=", integer_to_list(I)]
		 || {N, I} <- number_states(C)]]).

%%% The runtime numbers user states from 3, and it SKIPS a reserved name in the
%%% list: `#states FAILSAFE A B' gives A 3 and B 4, because FAILSAFE resolves to
%%% the built-in 2 and takes no slot. Numbering them here as written shifted
%%% every state by one and emitted `define FAILSAFE' twice -- a model of a
%%% different program than the one that runs, with nothing to show it.
%%% A duplicate is dropped for the same reason: the runtime keeps the first.
number_states(C) ->
    Names = user_states(C),
    lists:zip(Names,
	      lists:seq(?FIRST_USER_STATE,
			?FIRST_USER_STATE + length(Names) - 1)).

user_states(C) ->
    lists:foldl(fun(N, Acc) ->
			case is_builtin_state(N) orelse lists:member(N, Acc) of
			    true  -> Acc;
			    false -> Acc ++ [N]
			end
		end, [], maps:get(states, C)).

%%% The state numbers get names, so a gate reads `St == Home or St == Night'
%%% instead of `St == 3 or St == 4'. A state whose name is already taken -- by a
%%% signal, a #param or a varp keyword -- keeps its number, because defining it
%%% twice would either fail to parse or silently shadow the other one.
consts(C) ->
    ["\ndefine INIT ", integer_to_list(0), ";\n",
     "define NORMAL ", integer_to_list(1), ";\n",
     "define FAILSAFE ", integer_to_list(?FAILSAFE), ";\n",
     [["define ", N, " ", integer_to_list(V), ";\n"]
      || {N, V} <- number_states(C), state_has_name(N, C)],
     [["define ", varp_name(N), " ", integer_to_list(V), ";\n"]
      || {N, V} <- lists:sort(maps:to_list(maps:get(consts, C)))],
     [["define ", varp_name(N), " ", fdec(Q), ";\n"]
      || {N, Q} <- lists:sort(maps:to_list(maps:get(fconsts, C, #{})))]].

%% A state may be named only when nothing else claims the name.
state_has_name(N, C) ->
    (not maps:is_key(N, maps:get(sigs, C))) andalso
	(not maps:is_key(N, maps:get(consts, C))) andalso
	(not lists:member(N, keywords())) andalso
	varp_name(N) =:= N.

%% How to write a state in a formula: its name when it has one, else its number.
state_text(N, C) ->
    case is_builtin_state(N) of
	true -> N;                      % INIT, NORMAL, FAILSAFE are defined above
	false ->
	    case lists:keyfind(N, 1, number_states(C)) of
		{N, V} ->
		    case state_has_name(N, C) of
			true  -> N;
			false -> integer_to_list(V)
		    end;
		false -> "0"
	    end
    end.

%%% A signal is `state' when a rule writes it and every such rule could be
%%% translated; `input' when it is a sensor, or when it is written by a rule we
%%% had to give up on.
decls(C) ->
    Sigs = maps:get(sigs, C),
    Written = maps:get(written, C),
    Free = maps:get(free, C),
    Frozen = frozen(C),
    States = [N || N <- maps:get(order, C),
		   lists:member(N, Written), not lists:member(N, Free)],
    Edges = maps:get(edges, C, []),
    Inputs = inputs(C) -- Edges,
    Abs = [N || {N, _Ln} <- maps:get(abstract, C, [])],
    ["    state St:", integer_to_list(state_bits(C)), ";\n",
     [["    state ", inst_st(I), ":", integer_to_list(state_bits(C)),
       ";   // ", I, ".State\n"] || I <- maps:get(insts, C)],
     group("state", States, Sigs),
     case Frozen of
	 [] -> "";
	 _  -> ["    // #param: free in the first step, then never changes\n",
		group("state", Frozen, Sigs)]
     end,
     group("input", Inputs, Sigs),
     case maps:get(vedges, C, []) of
	 [] -> "";
	 Ves -> ["    // edge variables: last cycle's value\n",
		 "    state ",
		 lists:join(", ", [[prev(N), ":", decl_type(maps:get(N, Sigs))]
				   || N <- Ves]),
		 ";\n",
		 [["    init  ", prev(N), " == ", varp_name(N), ";\n"] || N <- Ves]]
     end,
     case Edges of
	 [] -> "";
	 _  -> ["    // edge pins: what the rules read, and this cycle's sample
",
		group("state", Edges, Sigs),
		"    input ", lists:join(", ", [[sample(N), ":1"] || N <- Edges]),
		";\n"]
     end,
     [["    // #buffer ", B, ": any bytes, and a frame or not, in every step\n"
       "    input ",
       lists:join(", ", [[byte_name(B, K), ":8"]
			 || K <- lists:seq(0, Size - 1)]),
       ", ", varp_name(B ++ "_rx"), ":1;\n"]
      || {B, Size} <- lists:sort(maps:to_list(maps:get(bufs, C)))],
     case maps:get(timers, C) of
	 [] -> "";
	 Ts -> ["    // timers: running, and ms since started (period when not)\n"
		"    state ",
		lists:join(", ", [[tname("run", T), ":1, ", tname("el", T), ":",
				   integer_to_list(bits(per_max(T, P, C))),
				   case dyn_period(T, C) of
				       true -> [", ", tname("per", T), ":",
						integer_to_list(bits(per_max(T, P, C)))];
				       false -> ""
				   end] || {T, P, _} <- Ts]),
		";\n"
		"    // ms that pass before the step, the same for every timer\n"
		"    input u_dt:", integer_to_list(bits(max_period(C))), ";\n",
		dt_assume(maps:get(dt, C))]
     end,
     case Abs of
	 [] -> "";
	 _  -> ["    // one per guard that could not be translated: free, so\n"
		"    // the rule MAY fire. See the note at the top.\n"
		"    input ",
		lists:join(", ", [[N, ":1"] || N <- Abs]), ";\n"]
     end].

%% #annotate varp dt: what a cycle can take, assumed in every step.
dt_assume({0, none}) -> "";
dt_assume({Lo, Hi}) ->
    ["    // #annotate varp dt: a cycle takes ",
     case Hi of none -> ""; _ -> ["at most ", integer_to_list(Hi), " ms"] end,
     case {Lo, Hi} of {0, _} -> ""; {_, none} -> ["at least ", integer_to_list(Lo), " ms"];
	 _ -> [" and at least ", integer_to_list(Lo)] end, "\n",
     [["    assume u_dt <= ", integer_to_list(Hi), ";\n"] || Hi =/= none],
     [["    assume u_dt >= ", integer_to_list(Lo), ";\n"] || Lo > 0]].

max_period(C) -> lists:max([per_max(T, P, C) || {T, P, _} <- maps:get(timers, C)]).

%% The names of a timer's model: run, el, fire, on, elapsed.
tname(Kind, T) -> "u_" ++ Kind ++ "_" ++ varp_name(T).

%%% What the program reads of a timer, from its two state variables and the
%%% time that passes. The input sweep comes first in a cycle: a timer that has
%%% run its period stops there and has fired, so the rules see it off.
timer_defs(C) ->
    case maps:get(timers, C) of
	[] -> "";
	Ts ->
	    ["\n    // timers: timeout(T), T, elapsed(T) in the cycle\n",
	     [begin
		  Run = tname("run", T),
		  Sum = [tname("el", T), " + u_dt"],
		  Ps = per_text(T, P, C),
		  ["    define ", tname("fire", T), "() ((", Run, " == 1) and (",
		   Sum, " >= ", Ps, "));\n"
		   "    define ", tname("on", T), "() ((", Run,
		   " == 1) and not (", tname("fire", T), "()));\n"
		   "    define ", tname("elapsed", T), "() ((", Sum, " >= ", Ps,
		   ") ? ", Ps, " : (", Sum, "));\n"]
	      end || {T, P, _} <- Ts]]
    end.

%% Free in every step: read and never written, or written by a rule this
%% translator cannot model.
inputs(C) ->
    Written = maps:get(written, C),
    Free = maps:get(free, C),
    Frozen = frozen(C),
    [N || N <- maps:get(order, C), not lists:member(N, Frozen),
	  (not lists:member(N, Written) andalso
	   not is_map_key(N, maps:get(cvals, C, #{})))
	      orelse lists:member(N, Free)].

group(_Kw, [], _Sigs) -> "";
group(Kw, Names, Sigs) ->
    ["    ", Kw, " ",
      lists:join(", ", [[varp_name(N), ":", decl_type(maps:get(N, Sigs))]
		       || N <- Names]),
     ";\n"].

decl_type(#{float := true})               -> "32/fixpoint";
decl_type(#{width := W, signed := true})  -> [integer_to_list(W), "/signed"];
decl_type(#{width := W, signed := false}) -> integer_to_list(W).

%% The #params no rule writes. One a rule does write is an ordinary variable.
frozen(C) ->
    Sigs = maps:get(sigs, C),
    [N || N <- maps:get(order, C), maps:get(kind, maps:get(N, Sigs)) =:= param,
	  not lists:member(N, maps:get(written, C))].

state_bits(C) ->
    bits(?FIRST_USER_STATE + length(maps:get(states, C))).

bits(N) when N < 2 -> 1;
bits(N) -> trunc(math:ceil(math:log2(N + 1))).

%%% A #local is a macro of the system, so a formula read by six rules is written
%%% once -- and `HighBeam()' in a rule reads as the source does. A macro that
%%% calls another must come after it, so they are emitted callee first.
local_defs(C) ->
    Locals = maps:get(locals, C),
    Ok = [N || N <- maps:get(lorder, C),
	       rng(field(N), C) =/= error orelse frng(field(N), C) =/= error],
    Order = lists:foldl(fun(N, Acc) -> local_dfs(N, Ok, C, Acc) end, [], Ok),
    case Order of
	[] -> "";
	_ ->
	    ["\n    // #local: inlined where it is read, in the same cycle\n",
	     [begin
		  L = maps:get(N, Locals),
		  E = maps:get(expr, L),
		  Body = case is_bool(E, C) of
			     true  -> vbool(E, C);
			     false -> stored(E, L, C)
			 end,
		  ["    define ", varp_name(N), "() ", paren(Body), ";\n"]
	      end || N <- Order]]
    end.

local_dfs(N, Ok, C, Acc) ->
    case lists:member(N, Acc) of
	true -> Acc;
	false ->
	    E = maps:get(expr, maps:get(N, maps:get(locals, C))),
	    Deps = [D || D <- names_in(E), lists:member(D, Ok), D =/= N],
	    lists:foldl(fun(D, A) -> local_dfs(D, Ok, C, A) end, Acc, Deps)
		++ [N]
    end.

field(N) -> {field, 0, {'WORD', 0, N}}.

names_in({field, _, {'WORD', _, N}}) -> [N];
names_in({field, _, {index, _, _, Ix}}) -> names_in(Ix);
names_in(T) when is_tuple(T) ->
    lists:append([names_in(X) || X <- tl(tuple_to_list(T))]);
names_in(L) when is_list(L) -> lists:append([names_in(X) || X <- L]);
names_in(_) -> [].

%%% The house starts in INIT with every signal at its declared value.
init_item(C) ->
    Sigs = maps:get(sigs, C),
    Written = maps:get(written, C),
    Free = maps:get(free, C),
    Vs = [N || N <- maps:get(order, C),
	       lists:member(N, Written), not lists:member(N, Free)],
    ["    init  St == INIT",
     [[" and ", inst_st(I), " == INIT"] || I <- maps:get(insts, C)],
     [[" and ", varp_name(N), " == ",
       init_text(maps:get(N, Sigs))]
      || N <- Vs],
     [[" and ", varp_name(N), " == ",
       integer_to_list(maps:get(rest, maps:get(N, Sigs)))]
      || N <- maps:get(edges, C, [])],
     [[" and ", tname("run", T), " == ", run0(On), " and ", tname("el", T),
       " == ", el0(P, On),
       case dyn_period(T, C) of
	   true -> [" and ", tname("per", T), " == ", integer_to_list(P)];
	   false -> ""
       end] || {T, P, On} <- maps:get(timers, C)],
     ";\n"].

%% A timer declared `= 1' is started by the setup, before the INIT cycle.
run0(true)  -> "1";
run0(false) -> "0".

el0(_P, true)  -> "0";
el0(P, false)  -> integer_to_list(P).

%%% ------------------------------------------------------- the next relation

transitions(C) ->
    Sigs = maps:get(sigs, C),
    Written = maps:get(written, C),
    Free = maps:get(free, C),
    Vs = [N || N <- maps:get(order, C),
	       lists:member(N, Written), not lists:member(N, Free)],
    [state_chain(C),
     [inst_state_chain(I, C) || I <- maps:get(insts, C)],
     [chain(V, C, Sigs) || V <- Vs],
     [timer_chain(T, C) || T <- maps:get(timers, C)],
     case maps:get(edges, C, []) of
	 [] -> "";
	 Es -> ["    // ---- edge pins: the sample is what the rules read next\n",
		[["    next  next(", varp_name(N), ") == ", sample(N), ";\n"]
		 || N <- Es]]
     end,
     case maps:get(vedges, C, []) of
	 [] -> "";
	 Ves -> ["    // ---- edge variables: what the cycle leaves is the next one's before\n",
		 [["    next  next(", prev(N), ") == ", varp_name(N), ";\n"]
		  || N <- Ves]]
     end,
     case frozen(C) of
	 [] -> "";
	 Ps -> ["    // ---- #param ", lists:duplicate(43, $-), "\n",
		[["    next  next(", varp_name(P), ") == ", varp_name(P), ";\n"]
		 || P <- Ps]]
     end].

%%% St has two implicit rules around the explicit ones:
%%%
%%%   FAILSAFE is sticky, at the TOP -- that is a runtime guarantee, not a rule
%%%   in the program, and nothing may override it.
%%%
%%%   INIT falls through to NORMAL at the BOTTOM, so an explicit `State = Home'
%%%   in #in INIT wins over it.
state_chain(C) ->
    Rules = [R || R = #{target := "State"} <- maps:get(rules, C)],
    Guards = [full_guard(R, C) || R <- Rules],
    Exprs  = [["next(St) == ", state_value(R, C)] || R <- Rules],
    ["    // ---- State ",
     lists:duplicate(50, $-), "\n",
     "    next  (St == FAILSAFE) implies (next(St) == FAILSAFE);\n",
     priority("St", lists:reverse(Guards), lists:reverse(Exprs),
	      [{"St == INIT", "next(St) == NORMAL"},  % INIT falls through
	       {none,         "next(St) == St"}],      % otherwise stay put
	      "(St != FAILSAFE)"),
     "\n"].

%% An instance's State: the same three rules, its own variable.
inst_state_chain(I, C) ->
    V = inst_st(I),
    Rules = [R || R = #{target := T, expr := E} <- maps:get(rules, C),
		  T =:= I ++ ".State", translatable(E, C)],
    Guards = [full_guard(R, rc(R, C)) || R <- Rules],
    Exprs  = [["next(", V, ") == ", state_value(R, rc(R, C))] || R <- Rules],
    ["    // ---- ", I, ".State ",
     lists:duplicate(max(1, 44 - length(I)), $-), "\n",
     "    next  (", V, " == FAILSAFE) implies (next(", V, ") == FAILSAFE);\n",
     priority(V, lists:reverse(Guards), lists:reverse(Exprs),
	      [{[V, " == INIT"], ["next(", V, ") == NORMAL"]},
	       {none,            ["next(", V, ") == ", V]}],
	      ["(", V, " != FAILSAFE)"]),
     "\n"].

%% `State = Home' assigns a state NAME, not a number.
state_value(#{expr := {field, _, {'WORD', _, N}}}, C) ->
    state_text(N, C);
state_value(#{expr := E}, C) ->
    vexpr(E, C, num).

%%% One variable's chain. Rules are reversed because the LAST rule in the file
%%% wins, and every earlier branch negates the guards of the later ones. The
%%% final branch holds the value, which is what makes the chain total.
chain(V, C, Sigs) ->
    Rules = [R || R = #{target := T} <- maps:get(rules, C), T =:= V],
    Guards = [full_guard(R, rc(R, C)) || R <- Rules],
    Sig = maps:get(V, Sigs),
    W = maps:get(width, Sig),
    Exprs = [["next(", varp_name(V), ") == ",
	      stored(maps:get(expr, R), Sig, rc(R, C))] || R <- Rules],
    ["    // ---- ", V, ":", integer_to_list(W), " ",
     lists:duplicate(max(1, 46 - length(V)), $-), "\n",
     [["    //   ", src_of(R, C), "\n"] || R <- Rules],
     priority(V, lists:reverse(Guards), lists:reverse(Exprs),
	      [{none, ["next(", varp_name(V), ") == ", varp_name(V)]}], none),
     "\n"].

%%% A timer's chain. A write is a request the output sweep acts on at the end
%%% of the cycle: `T = 1' starts it over from now, `T = 0' stops it, and the
%%% last rule to write it wins as for any variable. Unwritten, it runs on or
%%% stays stopped.
timer_chain({T, P, _On}, C) ->
    Rules = [R || R = #{target := T1, expr := E} <- maps:get(rules, C),
		  T1 =:= T, translatable(E, C)],
    Run = tname("run", T),
    El = tname("el", T),
    Start = ["(next(", Run, ") == 1) and (next(", El, ") == 0)"],
    %% Stopped, elapsed is the period: the one it will have, when it can change.
    Stop = ["(next(", Run, ") == 0) and (next(", El, ") == ",
	    case dyn_period(T, C) of
		true -> ["next(", tname("per", T), ")"];
		false -> integer_to_list(P)
	    end, ")"],
    Either = fun(Cond, A, B) ->
		     ["((", Cond, ") implies (", A, ")) and ((not (", Cond,
		      ")) implies (", B, "))"]
	     end,
    Write = fun(E) ->
		    case rng(E, C) of
			{ok, {0, 0}} -> Stop;
			{ok, {Lo, Hi}} when Lo > 0; Hi < 0 -> Start;
			_ -> Either(vexpr(E, C, bool), Start, Stop)
		    end
	    end,
    Guards = [full_guard(R, C) || R <- Rules],
    Exprs = [Write(maps:get(expr, R)) || R <- Rules],
    Keep = Either([tname("on", T), "()"],
		  ["(next(", Run, ") == 1) and (next(", El, ") == ", El,
		   " + u_dt)"], Stop),
    ["    // ---- timer ", T, " ", integer_to_list(P), " ms ",
     lists:duplicate(max(1, 40 - length(T)), $-), "\n",
     [["    //   ", src_of(R, C), "\n"] || R <- Rules],
     priority(T, lists:reverse(Guards), lists:reverse(Exprs),
	      [{none, Keep}], none),
     period_chain(T, P, C),
     "\n"].

%% A written period, as any variable: the last rule that fires wins, and a
%% cycle no rule writes it keeps it.
period_chain(T, P, C) ->
    case dyn_period(T, C) of
	false -> "";
	true ->
	    Per = tname("per", T),
	    Sig = #{width => bits(per_max(T, P, C)), signed => false},
	    Rules = [R || R = #{target := {part, T1, "period"}} <- maps:get(rules, C),
			  T1 =:= T],
	    Guards = [full_guard(R, C) || R <- Rules],
	    Exprs = [["next(", Per, ") == ", stored(maps:get(expr, R), Sig, C)]
		     || R <- Rules],
	    ["    // ---- ", T, ".period\n",
	     [["    //   ", src_of(R, C), "\n"] || R <- Rules],
	     priority(Per, lists:reverse(Guards), lists:reverse(Exprs),
		      [{none, ["next(", Per, ") == ", Per]}], none)]
    end.

stored(E, #{float := true}, C) ->
    {ok, R} = frng(E, C),
    case fits32(R) of
	true -> fx(E, C);
	false -> ["wrap(", fx(E, C), ", 32/fixpoint)"]
    end;
stored(E, Sig, C) ->
    {ok, R} = rng(E, C),
    wrap(vexpr(E, C, num), R, Sig).

%% Emit the chain. `Fallbacks' are lowest-priority {guard, expr} branches, tried
%% in order after every rule has missed, and they must between them cover
%% everything -- the last one has no guard. `Pre' is an extra conjunct on every
%% branch (used to keep St out of FAILSAFE, which is handled above the chain).
priority(_V, Guards, Exprs, Fallbacks, Pre) ->
    Items = zip_branches(Guards, Exprs, [], Pre),
    Missed = negate_all(Guards, Pre),
    [Items, fallbacks(Fallbacks, Missed, [])].

fallbacks([], _Missed, _Seen) -> [];
fallbacks([{G, E} | T], Missed, Seen) ->
    Cond = conj([Missed] ++ [["not ", paren(S)] || S <- Seen] ++
		    case G of none -> []; _ -> [paren(G)] end),
    [["    next  ", paren(Cond), " implies (", E, ");\n"]
     | fallbacks(T, Missed, Seen ++ case G of none -> []; _ -> [G] end)].

zip_branches([], [], _Seen, _Pre) -> [];
zip_branches([G | Gs], [E | Es], Seen, Pre) ->
    Cond = conj([pre(Pre)] ++ [["not ", paren(S)] || S <- Seen] ++ [paren(G)]),
    [["    next  ", paren(Cond), " implies (", E, ");\n"]
     | zip_branches(Gs, Es, Seen ++ [G], Pre)].

negate_all(Guards, Pre) ->
    conj([pre(Pre)] ++ [["not ", paren(G)] || G <- Guards]).

pre(none) -> [];
pre(S)    -> S.

conj(Parts) ->
    case [P || P <- Parts, P =/= []] of
	[]  -> "1 == 1";
	Ps  -> lists:join(" and ", Ps)
    end.

paren(X) -> ["(", X, ")"].

%%% The gate and the guard together. A rule inside `#in A B' runs only in those
%%% states; a LOOSE rule -- no #in at all -- runs only in INIT and NORMAL, which
%%% is the trap that bit home.csp three times and is why this is explicit.
full_guard(#{states := Gate, guard := G}, C) ->
    %% paren/1 on the gate is NOT cosmetic. `and' binds tighter than `or', so
    %% an unbracketed "St == 3 or St == 4 or St == 5" conjoined with a guard
    %% parses as "St == 3 or St == 4 or (St == 5 and guard)" -- true whenever
    %% the house is in the first state, whatever the guard says. That generated
    %% a counterexample out of thin air.
    conj([paren(gate_expr(Gate, C))] ++ guard_part(G, C)).

guard_part(undefined, _C) -> [];
guard_part(G, C)          -> [paren(vexpr(G, C, bool))].

gate_expr(all, _C) ->
    "St == INIT or St == NORMAL";           % loose: those two states only
gate_expr(always, _C) -> "1 == 1";
gate_expr({I, Names}, C) ->
    lists:join(" or ", [[inst_st(I), " == ", state_num(N, C)] || N <- Names]);
gate_expr(Names, C) ->
    lists:join(" or ", [["St == ", state_num(N, C)] || N <- Names]).

state_num(N, C) -> state_text(N, C).

%% An instance's State, as varp names it.
inst_st(I) -> varp_name(I ++ ".State").

is_inst_st(N, C) ->
    lists:any(fun(I) -> N =:= I ++ ".State" end, maps:get(insts, C)).

%%% ------------------------------------------------------------ expressions

%%% `num' yields a value, `bool' a condition, and varp keeps the two apart: a
%%% vector used as a condition is `X != 0' (C truthiness -- `X == 1' was wrong
%%% for anything wider than a bit), and a condition used as a value is
%%% `(c ? 1 : 0)'.
vexpr(E, C, bool) ->
    case is_bool(E, C) of
	true  -> vbool(E, C);
	false -> [paren(vnum(E, C)), " != 0"]
    end;
vexpr(E, C, num) ->
    case is_bool(E, C) of
	true  -> ["(", paren(vbool(E, C)), " ? 1 : 0)"];
	false -> vnum(E, C)
    end.

is_bool({abstracted, _, _}, _C) -> true;
is_bool({card, _, _, _}, _C) -> true;
is_bool({'!', _, _}, _C) -> true;
is_bool({Op, _, _, _}, _C) when ?IS_CMP(Op); ?IS_LOGIC(Op) -> true;
is_bool({field, _, {'WORD', _, N}}, C) ->
    case maps:find(N, maps:get(locals, C)) of
	{ok, L} -> is_bool(maps:get(expr, L), C);
	error   -> timer(N, C) =/= error
    end;
is_bool({field, _, {part, _, {'WORD', _, _T}, {'WORD', _, "fired"}}}, _C) ->
    true;
is_bool({call, _, {'WORD', _, "timeout"}, _}, _C) -> true;
is_bool({call, _, {'WORD', _, "after"}, [E]}, C) -> is_bool(E, C);
is_bool({call, _, {'WORD', _, F}, _}, _C) when F =:= "rising"; F =:= "falling" ->
    true;
is_bool(_, _C) -> false.

vbool({abstracted, Name, _Orig}, _C) -> [Name, " == 1"];
vbool({card, Q, N, Es}, C) ->
    ["[", Q, [[" ", N] || N =/= ""], "](",
     lists:join(", ", [vexpr(E, C, bool) || E <- Es]), ")"];
vbool({'!', _, M}, C) -> ["not ", paren(vexpr(M, C, bool))];
vbool({Op, _, L, R}, C) when ?IS_LOGIC(Op) ->
    [paren(vexpr(L, C, bool)), op(Op), paren(vexpr(R, C, bool))];
vbool({Op, _, L = {call, _, {'WORD', _, "progress"}, _}, R}, C) when ?IS_CMP(Op) ->
    {ok, {T, P, N, D}} = progress_cmp(L, R, C),
    [paren([integer_to_list(D), " * ", tmac("elapsed", T, C)]), op(Op),
     paren([integer_to_list(N), " * ", per_text(T, P, C)])];
vbool({Op, _, L, R = {call, _, {'WORD', _, "progress"}, _}}, C) when ?IS_CMP(Op) ->
    {ok, {T, P, N, D}} = progress_cmp(R, L, C),
    [paren([integer_to_list(N), " * ", per_text(T, P, C)]), op(Op),
     paren([integer_to_list(D), " * ", tmac("elapsed", T, C)])];
vbool({Op, _, L, R}, C) when ?IS_CMP(Op) ->
    case is_flt(L, C) orelse is_flt(R, C) of
	true -> [paren(fop(L, C)), op(Op), paren(fop(R, C))];
	false -> [paren(vexpr(L, C, num)), op(Op), paren(vexpr(R, C, num))]
    end;
vbool({field, _, {'WORD', _, N}}, C) ->          % a boolean local, a timer
    case {timer(N, C), maps:get(cycle, C, false)} of
	{{ok, _}, _} -> tmac("on", N, C);
	{error, false} -> [varp_name(N), "()"];
	{error, true} ->                       % a reach: the formula, inlined
	    vbool(maps:get(expr, maps:get(N, maps:get(locals, C))), C)
    end;
vbool({field, _, {part, _, {'WORD', _, T}, {'WORD', _, "fired"}}}, C) ->
    tmac("fire", T, C);
vbool({call, _, {'WORD', _, "timeout"}, [{field, _, {'WORD', _, T}}]}, C) ->
    tmac("fire", T, C);
vbool({call, _, {'WORD', _, "after"}, [E]}, C) ->
    vbool(E, C#{cycle => false});
%% In a reach an edge is in the cycle: the value before it against the one
%% after (a state), or the last sample against this one (an input).
vbool({call, _, {'WORD', _, F}, [{field, _, {'WORD', _, N}}]}, C = #{cycle := true}) ->
    {Was, Is} = case F of "rising" -> {"0", "1"}; "falling" -> {"1", "0"} end,
    X = varp_name(N),
    Before = case is_cycle_state(N, C) of
		 true  -> "u_p_" ++ X;
		 false -> "u_q_" ++ X
	     end,
    ["(", Before, " == ", Was, " and ", X, " == ", Is, ")"];
%% On a pin an edge is between what the rules read, last cycle's value, and
%% this cycle's sample: see edges/3. On a variable, between last cycle's
%% value and this one's: see vedges/3. Only a rule has the two;
%% check_props/1 keeps an edge out of a property.
vbool({call, _, {'WORD', _, F}, [{field, _, {'WORD', _, N}}]}, C) ->
    X = varp_name(N),
    case lists:member(N, maps:get(vedges, C, [])) of
	true ->
	    {Was, Is} = case F of "rising" -> {" == ", " != "};
				  "falling" -> {" != ", " == "} end,
	    ["(", prev(N), Was, "0 and ", X, Is, "0)"];
	false ->
	    {Was, Is} = case F of "rising" -> {"0", "1"}; "falling" -> {"1", "0"} end,
	    ["(", X, " == ", Was, " and ", sample(N), " == ", Is, ")"]
    end.

vnum({'INT', _, S}, _C) -> S;
vnum({'FLT', _, S}, _C) ->
    {ok, Q} = flit({'FLT', 0, S}),
    fdec(Q);
%% Q16.16 division as fix_div: by zero it is 0.
vnum({cval, V, F}, _C) -> cval_text(V, F);
vnum(E = {Op, Ln, L, R}, C) when (Op =:= '*' orelse Op =:= '/'),
				 (element(1, L) =:= field orelse
				  element(1, R) =:= field),
				 not (is_map_key(split, C) andalso
				      map_get(split, C) =:= E) ->
    case {two_valued(L, C), two_valued(R, C)} of
	{no, no} -> vnum1(E, C);
	{{ok, N, Vs}, _} -> split(N, Vs, fun(K) -> {Op, Ln, K, R} end, C);
	{no, {ok, N, Vs}} -> split(N, Vs, fun(K) -> {Op, Ln, L, K} end, C)
    end;
vnum({'/', _, L, R}, C) ->
    D = paren(fop(R, C)),
    ["((", D, " == 0) ? 0.0 : wrap(", paren(fop(L, C)), " / ", D,
     ", 32/fixpoint))"];
vnum({'*', _, L, R}, C) ->
    case is_flt(L, C) orelse is_flt(R, C) of
	true -> [paren(fop(L, C)), " * ", paren(fop(R, C))];
	false -> [paren(vexpr(L, C, num)), " * ", paren(vexpr(R, C, num))]
    end;
vnum({call, _, {'WORD', _, "trunc"}, [E]}, C) ->
    case is_flt(E, C) of
	true -> ["trunc", paren(fop(E, C))];
	false -> vnum(E, C)
    end;
vnum({call, _, {'WORD', _, "sign"}, [E]}, C) ->
    X = paren(case is_flt(E, C) of
		  true -> fop(E, C);
		  false -> vexpr(E, C, num)
	      end),
    ["((", X, " > 0) ? 1 : ((", X, " < 0) ? -1 : 0))"];
vnum({call, _, {'WORD', _, F}, As}, C) when F =:= "min"; F =:= "max";
					    F =:= "abs"; F =:= "clip" ->
    case is_flt({call, 0, {'WORD', 0, F}, As}, C) of
	true -> nfun_text(F, [fop(A, C) || A <- As]);
	false -> nfun_text(F, [vexpr(A, C, num) || A <- As])
    end;
%% fix_round: to the nearest, halves away from zero
vnum({call, _, {'WORD', _, "round"}, [E]}, C) ->
    case is_flt(E, C) of
	true ->
	    X = paren(fop(E, C)),
	    ["((", X, " < 0) ? 0 - floor(0.5 - ", X, ") : floor(", X, " + 0.5))"];
	false -> vnum(E, C)
    end;
vnum({field, _, {'WORD', _, "State"}}, C) -> cyc("St", C);   % s1.State: s1_State
vnum({field, _, {'WORD', _, N}}, C) ->
    case {is_map_key(N, maps:get(locals, C)), maps:get(cycle, C, false)} of
	{true, false} -> [varp_name(N), "()"];  % a macro, see local_defs/1
	{true, true} ->                         % a reach: the formula, inlined
	    L = maps:get(N, maps:get(locals, C)),
	    paren(stored(maps:get(expr, L), L, C));
	{false, _} ->
	    case {is_builtin_state(N) orelse
		  lists:keymember(N, 1, number_states(C)), cvals_of(N, C)} of
		{true, _} -> state_text(N, C);
		{false, [V]} -> cval_text(V, is_flt(field(N), C));  % see cvals/3
		{false, _} ->
		    case maps:find(N, maps:get(fields, C)) of
			{ok, F} -> field_text(F);
			error -> cyc(N, C)    % a signal or a define
		    end
	    end
    end;
vnum({call, _, {'WORD', _, "after"}, [E]}, C) ->
    vnum(E, C#{cycle => false});
%% A byte at a constant index is a name; at a variable one, a choice among the
%% bytes it can reach. Out of range reads byte 0, as the runtime does.
vnum({field, _, {index, _, {'WORD', _, B}, Ix}}, C) ->
    Size = maps:get(B, maps:get(bufs, C)),
    {ok, {Lo, Hi}} = rng(Ix, C),
    case Lo =:= Hi of
	true when Lo >= 0, Lo < Size -> byte_name(B, Lo);
	true -> byte_name(B, 0);
	false ->
	    I = paren(vnum(Ix, C)),
	    lists:foldr(fun(K, Else) ->
				["(", I, " == ", integer_to_list(K), " ? ",
				 byte_name(B, K), " : ", Else, ")"]
			end, byte_name(B, 0),
			lists:seq(max(1, Lo), min(Size - 1, Hi)))
    end;
%% A frame is seen the cycle after it is taken in, and INIT is the first
%% cycle: no rule there ever sees one.
vnum({field, _, {part, _, {'WORD', _, B}, {'WORD', _, "rx"}}}, C) ->
    ["(", cyc("St", C), " == INIT ? 0 : ", varp_name(B ++ "_rx"), ")"];
vnum({field, _, {part, _, {'WORD', _, T}, {'WORD', _, "period"}}}, C) ->
    {ok, {P, _}} = timer(T, C),
    per_text(T, P, C);
vnum({call, _, {'WORD', _, "elapsed"}, [{field, _, {'WORD', _, T}}]}, C) ->
    tmac("elapsed", T, C);
vnum({'-', _, M}, C) -> ["-", paren(vexpr(M, C, num))];
vnum({'~', _, M}, C) -> ["(-", paren(vexpr(M, C, num)), " - 1)"];
vnum({Op, _, L, R}, C) when ?IS_BITS(Op) ->
    vbits(Op, L, R, C);
vnum({Op, _, L, R}, C) when Op =:= '<<'; Op =:= '>>' ->  % see rng/2
    case rng(R, C) of
	{ok, {K, K}} -> vshift(Op, L, K, C);
	{ok, {K0, K1}} ->
	    Amt = paren(vexpr(R, C, num)),
	    lists:foldr(fun(K, Else) ->
				["(", Amt, " == ", integer_to_list(K), " ? ",
				 vshift(Op, L, K, C), " : ", Else, ")"]
			end, vshift(Op, L, K1, C), lists:seq(K0, K1 - 1))
    end;
vnum({'%', _, L, R}, C) ->
    case vsigned(L, C) orelse vsigned(R, C) of
	false -> [paren(vexpr(L, C, num)), op('%'), paren(vexpr(R, C, num))];
	true ->
	    Lt = paren(vexpr(L, C, num)),
	    Rt = ["wrap(", vexpr(R, C, num), ", 32/unsigned)"],
	    ["(", Lt, " >= 0 ? (wrap(", Lt, ", 32/unsigned) % ", Rt,
	     ") : -(wrap(-", Lt, ", 32/unsigned) % ", Rt, "))"]
    end;
vnum(E = {Op, _, L, R}, C) ->
    case is_flt(E, C) of
	true -> [paren(fx(L, C)), op(Op), paren(fx(R, C))];
	false -> [paren(vexpr(L, C, num)), op(Op), paren(vexpr(R, C, num))]
    end.

%% A shift by the constant K.
vshift(Op, L, K, C) ->
    {ok, {_, B}} = rng(L, C),
    case Op =:= '<<' andalso (B bsl K) >= 1 bsl 31 of
	false -> paren([paren(vexpr(L, C, num)), op(Op), integer_to_list(K)]);
	true ->
	    Mask = integer_to_list((1 bsl (32 - K)) - 1),
	    T = paren([paren([paren(vexpr(L, C, num)), " & ", Mask]), op(Op),
		       integer_to_list(K)]),
	    case B >= 1 bsl 31 of
		true  -> T;
		false -> ["((", T, ") >= 2147483648 ? (", T, ") - 4294967296 : (",
			  T, "))"]
	    end
    end.

byte_name(B, K) -> varp_name(B ++ "_b" ++ integer_to_list(K)).

%% A #field, bit by bit as csp_bits_get reads it: little, value bit k is
%% stream bit pos+k; big, value bit n-1-k is stream bit pos+k, and the bits of
%% a byte count from its top. Stream bit b is in byte b div 8. Signed reads
%% the n bits as two's complement. Masks and shifts by constants are wiring
%% in varp.
field_text(#{buf := B, pos := Pos, n := N, big := Big, signed := Sg}) ->
    Bit = fun(J) ->
		  Sb = case Big of
			   true -> Pos + (N - 1 - J);
			   false -> Pos + J
		       end,
		  In = case Big of
			   true -> 7 - (Sb band 7);
			   false -> Sb band 7
		       end,
		  ["(((", byte_name(B, Sb bsr 3), " >> ", integer_to_list(In),
		   ") & 1) << ", integer_to_list(J), ")"]
	  end,
    U = ["(", lists:join(" | ", [Bit(J) || J <- lists:seq(0, N - 1)]), ")"],
    case Sg of
	true -> ["wrap(", U, ", ", integer_to_list(N), "/signed)"];
	false -> U
    end.

field_range(#{n := N, signed := true}) -> {-(1 bsl (N - 1)), (1 bsl (N - 1)) - 1};
field_range(#{n := N}) -> {0, (1 bsl N) - 1}.

%% varp's bitwise operators are right on non-negative VALUES only (-1 & 0xFFFF
%% is -1 there), so an operand that can be negative is first made its 32 bit
%% unsigned self, and the result read back as a signed 32 bit word.
vbits(Op, L, R, C) ->
    {ok, RL} = rng(L, C),
    {ok, RR} = rng(R, C),
    %% Bracketed whole: varp's `==' binds tighter than `&', as C's does, and
    %% `next(X) == A & 1' was `(next(X) == A) & 1'.
    T = paren([paren(u32(vexpr(L, C, num), RL)), op(Op),
	       paren(u32(vexpr(R, C, num), RR))]),
    case bits_range(Op, RL, RR) of
	{Lo, _} when Lo >= 0 -> T;
	_ -> ["((", T, ") >= 2147483648 ? (", T, ") - 4294967296 : (", T, "))"]
    end.

u32(T, {Lo, _}) when Lo >= 0 -> T;
u32(T, _) -> ["((", T, ") < 0 ? (", T, ") + 4294967296 : (", T, "))"].

%% Fold a value into a stored width: varp's wrap(E, T), the low bits read as
%% the target's type, when the interval says it may not fit.
wrap(T, R, Sig) ->
    case fits(R, Sig) of
	true -> T;
	false -> ["wrap(", T, ", ", wrap_type(Sig), ")"]
    end.

wrap_type(#{float := true}) -> "32/fixpoint";
wrap_type(#{width := W, signed := true}) -> [integer_to_list(W), "/signed"];
wrap_type(#{width := W}) -> [integer_to_list(W), "/unsigned"].

op('&&') -> " and ";
op('||') -> " or ";
op(Op)   -> [" ", atom_to_list(Op), " "].

%%% The source line, as a comment above each chain, so the model can be read
%%% against the program without holding both files open.
src_of(#{target := {part, N, P}} = R, C) -> src_of(R#{target := N ++ "." ++ P}, C);
src_of(#{target := T, expr := E, guard := G, line := Ln, file := F}, C) ->
    [loc(Ln, F), ": ", T, " = ",
     vexpr(E, C, num),
     case G of
	 undefined -> "";
	 {abstracted, N, _} -> [" ? <untranslatable, free as ", N, ">"];
	 _ -> [" ? ", vexpr(G, C, bool)]
     end].

footer(C) ->
    case maps:get(skipped, C) of
	[] -> "";
	Rs -> ["\n// NOT TRANSLATED (", integer_to_list(length(Rs)),
	       " rules), because of a part, a call, an array or a hole (_):\n",
	       [["//   line ", loc(maps:get(line, R), maps:get(file, R)), "\n"]
		|| R <- Rs]]
    end.

%%% -------------------------------------------------------------- self check
%%%
%%% Generate for every example and ask varp two questions about each: does it
%%% PARSE, and does the transition relation have any transitions at all. The
%%% second is the one that matters -- a generator that emits an inconsistent
%%% `next' makes every property provable and every question answerable with
%%% "impossible", which looks authoritative and is worthless.
%%%
%%%     candyspeak_varp:check("../examples/*.csp", "/path/to/varp.sh").

check(Wildcard, VarpSh) ->
    Files = filelib:wildcard(Wildcard),
    R = [{F, check_one(F, VarpSh)} || F <- Files],
    Ok = [F || {F, ok} <- R],
    Bad = [{F, W} || {F, W} <- R, W =/= ok],
    io:format("~w files: ~w consistent, ~w not~n",
	      [length(R), length(Ok), length(Bad)]),
    [io:format("  ~-28s ~p~n", [filename:basename(F), W]) || {F, W} <- Bad],
    {length(Ok), Bad}.

check_one(File, VarpSh) ->
    Tmp = "/tmp/csp_varp_check.varp",
    case translate(File) of
	{ok, Io} ->
	    ok = file:write_file(Tmp, Io),
	    %% `bmc --runs' unrolls the transition relation and ignores the
	    %% invariant, so the file is asked the question as generated. This
	    %% used to strip the property with string surgery and write a second
	    %% file, which broke whenever the line's formatting changed.
	    Out = os:cmd(VarpSh ++ " bmc --runs --k-min 2 --k-max 2"
			 " --trace false " ++ Tmp ++ " 2>&1 | tail -1"),
	    case string:find(Out, "% 1") of
		nomatch -> {no_transitions, string:trim(Out)};
		_       -> ok
	    end;
	Error -> {translate_failed, Error}
    end.
