# frozen_string_literal: true
# typed: true

module T::Private::Methods::CallValidation
  CallValidation = T::Private::Methods::CallValidation
  Modes = T::Private::Methods::Modes

  KERNEL_TO_S = Kernel.instance_method(:to_s)
  MODULE_TO_S = Module.instance_method(:to_s)
  private_constant(:KERNEL_TO_S, :MODULE_TO_S)

  # Wraps a method with a layer of validation for the given type signature.
  # This wrapper is meant to be fast, and is applied by a previous wrapper,
  # which was placed by `_on_method_added`.
  #
  # @param method_sig [T::Private::Methods::Signature]
  # @return [UnboundMethod] the new wrapper method (or the original one if we didn't wrap it)
  def self.wrap_method_if_needed(mod, method_sig, original_method)
    dispatch_wrap(mod, method_sig, original_method)
    # Return the newly created method (or the original one if we didn't replace it)
    mod.instance_method(method_sig.method_name)
  end

  # Does the same dispatch as `wrap_method_if_needed`, minus the trailing `mod.instance_method`
  # re-fetch. `Methods.unwrap_method` only needs the side effect (some method landing on `mod`
  # under `method_sig.method_name`) plus the registry key, and every branch below defines its
  # replacement directly on `mod`, so that key is exactly `[mod, method_sig.method_name]` --
  # `unwrap_method` derives it without paying for the fetch.
  def self.dispatch_wrap(mod, method_sig, original_method)
    original_visibility = T::Private::ClassUtils.visibility_method_name(mod, method_sig.method_name)
    if method_sig.mode == T::Private::Methods::Modes.abstract
      create_abstract_wrapper(mod, method_sig.method_name, original_visibility)
    # Do nothing in this case; this method was not wrapped in _on_method_added.
    elsif method_sig.defined_raw
    # Note, this logic is duplicated (intentionally, for micro-perf) at `Methods._on_method_added`,
    # make sure to keep changes in sync.
    # This is a trapdoor point for each method:
    # if a given method is wrapped, it stays wrapped; and if not, it's never wrapped.
    # (Therefore, we need the `@wrapped_tests_with_validation` check in `T::RuntimeLevels`.)
    elsif method_sig.check_level == :always || (method_sig.check_level == :tests && T::Private::RuntimeLevels.check_tests?)
      create_validator_method(mod, original_method, method_sig, original_visibility)
    else
      T::Configuration.without_ruby_warnings do
        # get all the shims out of the way and put back the original method
        T::Private::DeclState.current.without_on_method_added do
          T::Private::ClassUtils.def_with_visibility(mod, method_sig.method_name, original_visibility, original_method)
        end
      end
    end
  end

  @is_allowed_to_have_fast_path = true
  def self.is_allowed_to_have_fast_path
    @is_allowed_to_have_fast_path
  end

  def self.disable_fast_path
    @is_allowed_to_have_fast_path = false
  end

  def self.create_abstract_wrapper(mod, method_name, original_visibility)
    T::Configuration.without_ruby_warnings do
      T::Private::DeclState.current.without_on_method_added do
        mod.module_eval(<<~METHOD, __FILE__, __LINE__ + 1)
          #{original_visibility}

          def #{method_name}(...)
            # We allow abstract methods to be implemented by things further down the ancestor chain.
            # So, if a super method exists, call it.
            if defined?(super)
              super
            else
              raise NotImplementedError.new(
                "The method `#{method_name}` on #{mod} is declared as `abstract`. It does not have an implementation."
              )
            end
          end
        METHOD
      end
    end
  end

  def self.create_validator_method(mod, original_method, method_sig, original_visibility)
    # Wrapper-shape decisions must read the parameters of the method actually being wrapped, not
    # unconditionally `method_sig.parameters` (captured at sig-build time). The two diverge when a
    # sig'd method is re-wrapped over a different implementation: a stub redefined as
    # `def m(*args, **kwargs, &blk)` then re-validated against the original fixed-arity sig would
    # otherwise pick a fixed-arity wrapper, which binds args to named positionals and forwards them
    # without the `ruby2_keywords` flag, turning a trailing `key: val` into a positional hash. On the
    # common path -- first wrap, where `original_method` is the very method the Signature was built
    # from -- `method_sig.parameters` already *is* that method's parameters, so reuse it instead of
    # re-deriving the same array; only pay for a fresh `original_method.parameters` when wrapping over
    # a genuinely different implementation.
    parameters = original_method.equal?(method_sig.method) ? method_sig.parameters : original_method.parameters
    # Signature-only facts (independent of `parameters` and the live fast-path flag), computed once
    # per Signature and reused across every re-wrap. See `Signature#wrapper_shape`.
    can_skip_block_type, all_args_simple, return_is_simple, return_is_void, return_is_ignorable =
      method_sig.wrapper_shape

    has_fixed_arity = method_sig.kwarg_types.empty? && method_sig.rest_type.nil? && method_sig.keyrest_type.nil? &&
      parameters.all? { |(kind, _name)| kind == :req || kind == :block }

    ok_for_fast_path = has_fixed_arity && can_skip_block_type && !method_sig.bind && method_sig.arg_types.length < 5 && is_allowed_to_have_fast_path

    # Like `ok_for_fast_path`, but for the specialized wrappers below, each of
    # which supports exactly one extra call shape (kwargs, a required block, or
    # optional positional args) on top of what the fast/medium wrappers support.
    ok_for_specialized_path = !ok_for_fast_path && !method_sig.bind && method_sig.rest_type.nil? &&
      method_sig.keyrest_type.nil? && method_sig.arg_types.length < 5 && is_allowed_to_have_fast_path

    # Restricted to methods with no positional args. The kwargs wrapper's `|**kwargs, &blk|` declares a
    # keyword-rest, which would capture a bare `key: val` hash that a method with a positional parameter
    # expects to receive positionally, starving that parameter. All-kwargs methods have no such parameter,
    # so the wrapper matches a direct call. (Most kwargs-shaped sigs take only kwargs.)
    kwargs_path = ok_for_specialized_path && can_skip_block_type && !method_sig.kwarg_types.empty? &&
      method_sig.arg_types.empty? &&
      parameters.all? { |(kind, _name)| kind == :key || kind == :keyreq || kind == :block }

    required_block_path = ok_for_specialized_path && !can_skip_block_type && has_fixed_arity

    # At least one param is `:opt` here (otherwise `ok_for_fast_path` would hold). The wrapper forwards
    # through a `ruby2_keywords`-flagged `|*args, &blk|` splat (see below), not named optional parameters:
    # named params have no `*rest` for `def_with_visibility` to flag, so a trailing `key: val` that Ruby
    # packs into an optional positional would lose the keyword flag the slow path preserves.
    optional_args_path = ok_for_specialized_path && can_skip_block_type && method_sig.kwarg_types.empty? &&
      parameters.all? { |(kind, _name)| kind == :req || kind == :opt || kind == :block }

    # Mixes kwargs with positional args and/or a rest arg -- a shape excluded from every wrapper above
    # (`kwargs_path` requires no positionals and no rest), so it would otherwise fall to the slow path.
    # Unlike the wrappers above, this one keeps the slow path's own `ruby2_keywords`-flagged `|*args, &blk|`
    # splat and `bind_call` forwarding, so argument splitting and every raised error match the slow path
    # exactly; it just unrolls the generic `each_args_value_type` loop. Excludes `bind` and keyrest, which
    # the slow path handles specially. See `create_validator_method_kwargs_positional`.
    kwargs_positional_path = !ok_for_fast_path && !method_sig.bind && can_skip_block_type &&
      method_sig.keyrest_type.nil? && !method_sig.kwarg_types.empty? &&
      (!method_sig.arg_types.empty? || !method_sig.rest_type.nil?) &&
      method_sig.arg_types.length < 5 && is_allowed_to_have_fast_path

    all_args_are_simple = ok_for_fast_path && all_args_simple

    simple_method = all_args_are_simple && return_is_simple
    simple_procedure = all_args_are_simple && return_is_void

    returns_anything_method = all_args_are_simple && return_is_ignorable

    T::Configuration.without_ruby_warnings do
      T::Private::DeclState.current.without_on_method_added do
        if simple_method
          create_validator_method_fast(mod, original_method, method_sig, original_visibility)
        elsif returns_anything_method
          create_validator_method_skip_return_fast(mod, original_method, method_sig, original_visibility)
        elsif simple_procedure
          create_validator_procedure_fast(mod, original_method, method_sig, original_visibility)
        elsif ok_for_fast_path && return_is_void
          create_validator_procedure_medium(mod, original_method, method_sig, original_visibility)
        elsif ok_for_fast_path && return_is_ignorable
          create_validator_method_skip_return_medium(mod, original_method, method_sig, original_visibility)
        elsif ok_for_fast_path
          create_validator_method_medium(mod, original_method, method_sig, original_visibility)
        elsif kwargs_path
          create_validator_method_kwargs(mod, original_method, method_sig, original_visibility)
        elsif required_block_path
          create_validator_method_with_block(mod, original_method, method_sig, original_visibility)
        elsif optional_args_path
          create_validator_method_optional_args(mod, original_method, method_sig, original_visibility)
        elsif kwargs_positional_path
          create_validator_method_kwargs_positional(mod, original_method, method_sig, original_visibility)
        elsif can_skip_block_type
          # The Ruby VM already validates that any block passed to a method
          # must be either `nil` or a `Proc` object, so there's no need to also
          # have sorbet-runtime check that.
          create_validator_slow_skip_block_type(mod, original_method, method_sig, original_visibility)
        else
          create_validator_slow(mod, original_method, method_sig, original_visibility)
        end
      end
      mod.send(original_visibility, method_sig.method_name)
    end
  end

  def self.create_validator_slow_skip_block_type(mod, original_method, method_sig, original_visibility)
    # ruby2_keywords: :always -- the block below is `|*args, &blk|` (bare rest, no keywords).
    T::Private::ClassUtils.def_with_visibility(mod, method_sig.method_name, original_visibility, ruby2_keywords: :always) do |*args, &blk|
      CallValidation.validate_call_skip_block_type(self, original_method, method_sig, args, blk)
    end
  end

  def self.validate_call_skip_block_type(instance, original_method, method_sig, args, blk)
    # This method is called for every `sig`. It's critical to keep it fast and
    # reduce number of allocations that happen here.

    if method_sig.bind && !method_sig.bind.valid?(instance)
      CallValidation.report_error(
        method_sig,
        method_sig.bind.error_message_for_obj(instance),
        'Bind',
        nil,
        method_sig.bind,
        instance
      )
    end

    # NOTE: We don't bother validating for missing or extra kwargs;
    # the method call itself will take care of that.
    method_sig.each_args_value_type(args) do |name, arg, type|
      unless type.valid?(arg)
        CallValidation.report_error(
          method_sig,
          type.error_message_for_obj(arg),
          'Parameter',
          name,
          type,
          arg,
          caller_offset: 2
        )
      end
    end

    # The original method definition allows passing `nil` for the `&blk`
    # argument, so we do not have to do any method_sig.block_type type checks
    # of our own.

    # The following line breaks are intentional to show nice pry message










    # PRY note:
    # this code is sig validation code.
    # Please issue `finish` to step out of it

    return_value = original_method.bind_call(instance, *args, &blk)

    # The only type that is allowed to change the return value is `.void`.
    # It ignores what you returned and changes it to be a private singleton.
    if method_sig.effective_return_type.is_a?(T::Private::Types::Void)
      T::Private::Types::Void::VOID
    else
      unless method_sig.effective_return_type.valid?(return_value)
        CallValidation.report_error(
          method_sig,
          method_sig.effective_return_type.error_message_for_obj(return_value),
          'Return value',
          nil,
          method_sig.effective_return_type,
          return_value,
        )
      end
      return_value
    end
  end

  def self.create_validator_slow(mod, original_method, method_sig, original_visibility)
    # ruby2_keywords: :always -- the block below is `|*args, &blk|` (bare rest, no keywords).
    T::Private::ClassUtils.def_with_visibility(mod, method_sig.method_name, original_visibility, ruby2_keywords: :always) do |*args, &blk|
      CallValidation.validate_call(self, original_method, method_sig, args, blk)
    end
  end

  # Specialized validator for sigs that combine positional args (and/or a rest arg) with keyword args.
  # That shape is excluded from every wrapper in `create_validator_method`, so it would otherwise use
  # `create_validator_slow_skip_block_type`. This is a hand-written, inlined specialization of that slow
  # path: it keeps the same `ruby2_keywords`-flagged `|*args, &blk|` binding (applied by
  # `def_with_visibility` because the block has a rest and no keywords) and the same `bind_call`
  # forwarding, so argument splitting and every raised error (types, arity, missing/unknown keywords)
  # are identical to the slow path. The win comes from unrolling `Signature#each_args_value_type` and
  # using `valid?` on the hot path instead of always building an `error_message_for_obj`.
  # Chosen only when `method_sig.bind` and `keyrest_type` are absent and the block type is skippable.
  def self.create_validator_method_kwargs_positional(mod, original_method, method_sig, original_visibility)
    arg_types = method_sig.arg_types
    arg_count = arg_types.length
    req_arg_count = method_sig.req_arg_count
    kwarg_types = method_sig.kwarg_types
    rest_type = method_sig.rest_type
    rest_name = method_sig.rest_name
    return_type = method_sig.effective_return_type
    return_type = nil if return_type.is_a?(T::Private::Types::Void)

    # ruby2_keywords: :always -- the block below is `|*args, &blk|` (bare rest, no keywords). If this
    # block's parameter list ever changes (e.g. to accept `**kwargs` directly), this must go back to
    # :detect (or be removed, if `ruby2_keywords` no longer applies).
    T::Private::ClassUtils.def_with_visibility(mod, method_sig.method_name, original_visibility, ruby2_keywords: :always) do |*args, &blk|
      # Split off a trailing kwargs hash exactly like `Signature#each_args_value_type` does (this path is
      # only chosen when `kwarg_types` is non-empty and there is no keyrest, so the general condition there
      # reduces to this). NOTE: like the slow path, we don't validate for missing or extra kwargs; the
      # `bind_call` below reproduces Ruby's own errors for those.
      args_length = args.length
      if args_length > req_arg_count && (last_arg = args[-1]).is_a?(Hash)
        kwargs = last_arg
        args_length -= 1
      else
        kwargs = nil
      end

      if rest_type.nil? && (args_length < req_arg_count || args_length > arg_count)
        expected_str = req_arg_count.to_s
        expected_str += "..#{arg_count}" if arg_count != req_arg_count
        raise ArgumentError.new("wrong number of arguments (given #{args_length}, expected #{expected_str})")
      end

      it = 0
      while it < args_length && it < arg_count
        arg_type = arg_types[it]
        arg = args[it]
        unless arg_type[1].valid?(arg)
          CallValidation.report_error(
            method_sig,
            arg_type[1].error_message_for_obj(arg),
            'Parameter',
            arg_type[0],
            arg_type[1],
            arg,
            caller_offset: -1
          )
        end
        it += 1
      end

      if rest_type
        while it < args_length
          arg = args[it]
          unless rest_type.valid?(arg)
            CallValidation.report_error(
              method_sig,
              rest_type.error_message_for_obj(arg),
              'Parameter',
              rest_name,
              rest_type,
              arg,
              caller_offset: -1
            )
          end
          it += 1
        end
      end

      kwargs&.each do |name, val|
        type = kwarg_types[name]
        next unless type
        next if type.valid?(val)
        CallValidation.report_error(
          method_sig,
          type.error_message_for_obj(val),
          'Parameter',
          name,
          type,
          val,
          caller_offset: 1
        )
      end

      return_value = original_method.bind_call(self, *args, &blk)
      if return_type.nil?
        T::Private::Types::Void::VOID
      else
        unless return_type.valid?(return_value)
          message = method_sig.effective_return_type.error_message_for_obj(return_value)
          if message
            CallValidation.report_error(
              method_sig,
              message,
              'Return value',
              nil,
              method_sig.effective_return_type,
              return_value,
              caller_offset: -1
            )
          end
        end
        return_value
      end
    end
  end

  def self.validate_call(instance, original_method, method_sig, args, blk)
    # This method is called for every `sig`. It's critical to keep it fast and
    # reduce number of allocations that happen here.

    if method_sig.bind && !method_sig.bind.valid?(instance)
      CallValidation.report_error(
        method_sig,
        method_sig.bind.error_message_for_obj(instance),
        'Bind',
        nil,
        method_sig.bind,
        instance
      )
    end

    # NOTE: We don't bother validating for missing or extra kwargs;
    # the method call itself will take care of that.
    method_sig.each_args_value_type(args) do |name, arg, type|
      unless type.valid?(arg)
        CallValidation.report_error(
          method_sig,
          type.error_message_for_obj(arg),
          'Parameter',
          name,
          type,
          arg,
          caller_offset: 2
        )
      end
    end

    # The Ruby VM already checks that `&blk` is either a `Proc` type or `nil`:
    # https://github.com/ruby/ruby/blob/v2_7_6/vm_args.c#L1150-L1154
    # And `T.proc` types don't (can't) do any runtime arg checking, so we can
    # save work by simply checking that `blk` is non-nil (if the method allows
    # `nil` for the block, it would not have used this validate_call path).
    unless blk
      # Have to use `&&` on a nil-safe local here, because it's technically a
      # public API that people can _always_ call `validate_call` to validate any
      # signature (i.e., the faster validators are merely optimizations).
      # In practice, this only affects the first call to the method (before the
      # optimized validators have a chance to replace the initial, slow
      # wrapper).
      block_type = method_sig.block_type
      if block_type && !block_type.valid?(blk)
        CallValidation.report_error(
          method_sig,
          block_type.error_message_for_obj(blk),
          'Block parameter',
          method_sig.block_name,
          block_type,
          blk
        )
      end
    end

    # The following line breaks are intentional to show nice pry message










    # PRY note:
    # this code is sig validation code.
    # Please issue `finish` to step out of it

    return_value = original_method.bind_call(instance, *args, &blk)

    # The only type that is allowed to change the return value is `.void`.
    # It ignores what you returned and changes it to be a private singleton.
    if method_sig.effective_return_type.is_a?(T::Private::Types::Void)
      T::Private::Types::Void::VOID
    else
      unless method_sig.effective_return_type.valid?(return_value)
        CallValidation.report_error(
          method_sig,
          method_sig.effective_return_type.error_message_for_obj(return_value),
          'Return value',
          nil,
          method_sig.effective_return_type,
          return_value,
        )
      end
      return_value
    end
  end

  # Get the name of a method owner via its `.to_s`, but fallback if its implementation raises or returns `nil`.
  private_class_method def self.safe_method_owner_to_s(method_owner)
    case method_owner
    when Module # methods are usually owned by a Class or Module...
      MODULE_TO_S.bind_call(method_owner)
    else # ... but could be a singleton method on any kind of Object.
      KERNEL_TO_S.bind_call(method_owner)
    end
  end

  def self.report_error(method_sig, error_message, kind, name, type, value, caller_offset: 0)
    caller_loc = T.must(caller_locations(3 + caller_offset, 1))[0]
    method = method_sig.method
    definition_file, definition_line = method.source_location

    owner = method.owner
    pretty_method_name =
      if owner.singleton_class? && owner.respond_to?(:attached_object)
        # attached_object is new in Ruby 3.2
        "#{safe_method_owner_to_s(owner.attached_object)}.#{method.name}"
      else
        "#{safe_method_owner_to_s(owner)}##{method.name}"
      end

    pretty_message = "#{kind}#{name ? " '#{name}'" : ''}: #{error_message}\n" \
      "Caller: #{caller_loc&.path}:#{caller_loc&.lineno}\n" \
      "Definition: #{definition_file}:#{definition_line} (#{pretty_method_name})"

    T::Configuration.call_validation_error_handler(
      method_sig,
      message: error_message,
      pretty_message: pretty_message,
      kind: kind,
      name: name,
      type: type,
      value: value,
      location: caller_loc
    )
  end
end

require_relative './call_validation_2_7'
