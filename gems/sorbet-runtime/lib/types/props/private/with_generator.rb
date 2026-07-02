# frozen_string_literal: true
# typed: false

module T::Props
  module Private
    # Generates a specialized `with` (copy-update) implementation for a subclass
    # of T::Props::Serializable.
    #
    # The default `with` round-trips through `from_hash(serialize.merge(changed))`,
    # which serialize-transforms every prop, builds two intermediate hashes, then
    # deserialize-transforms every prop again. For an eligible class we instead
    # allocate the copy directly and compute each prop's value in one pass:
    #
    #   * A CHANGED prop reuses the from_hash DESERIALIZE transform verbatim on the
    #     (recursively-stringified) supplied value.
    #   * An UNCHANGED prop needs `deserialize(serialize(old))`; rather than
    #     materialize the serialized value and transform it twice, we emit the
    #     FUSED round-trip (see roundtrip_transform): a plain container collapses
    #     dup-of-dup to a single `dup`, and a typed/subdoc collection maps each
    #     element through serialize-then-deserialize in one pass instead of
    #     building an intermediate serialized collection. Each fused expression is
    #     the exact composition of the SerializerGenerator/DeserializerGenerator
    #     fragments (verified element-wise) with one fewer copy per collection.
    #
    # The entry point runs on the OLD instance, so it reads each `@ivar` directly
    # (no per-prop instance_variable_get), computes v1..vN as locals, then hands
    # them to a generated setter companion (__t_props_generated_with_apply) that
    # does nothing but `@p1 = v1; ...` on the freshly-allocated copy.
    #
    # Semantics -- default resurrection, required_prop_missing_from_{serialize,
    # deserialize} bookkeeping and ordering, NoMethodError handling, extra-props
    # handling -- are preserved exactly: any shape we cannot reproduce verbatim (VM
    # serde mode, overridden serialize/deserialize/from_hash/with_existing_hash,
    # dont_store props, unsafe names) falls back to the byte-identical delegating
    # body, and at runtime any input with extra props or unknown keys, any nil
    # required ivar, or any error raised while copying delegates to the original
    # `with_existing_hash(changed_props, existing_hash: self.serialize)` path so its
    # exact messages, source-context wrapping, and T::Configuration hook firings are
    # produced by the real serialize/deserialize path rather than reproduced.
    module WithGenerator
      CAN_USE_SYMBOL_NAME = RUBY_VERSION >= "3.3.0"

      # fast_sources produces both bodies from one eligibility decision + one
      # derivation pass; the decorator's :generate_with_source concatenates them
      # into a single lazily-compiled source, falling back to these delegating/
      # no-op bodies when the fast path is unavailable (fast_sources => nil). See
      # T::Props::Serializable::DecoratorMethods#generate_with_source.

      def self.delegating_with_source
        <<~RUBY
          def __t_props_generated_with(changed_props)
            with_existing_hash(changed_props, existing_hash: self.serialize)
          end
        RUBY
      end

      def self.noop_apply_source
        <<~RUBY
          def __t_props_generated_with_apply(old, changed)
            nil
          end
        RUBY
      end

      # Whether the class's serialize/deserialize/with round-trip is exactly the
      # stock one, so the fast path can reproduce it. Mirrors the owner checks that
      # gate maybe_specialize_from_hash. Anything unproven => delegate.
      def self.eligible?(decorator, props)
        return false if T::Configuration.use_vm_prop_serde?

        cls = decorator.decorated_class
        return false unless cls.instance_method(:serialize).owner == T::Props::Serializable
        return false unless cls.instance_method(:deserialize).owner == T::Props::Serializable
        return false unless cls.instance_method(:with_existing_hash).owner == T::Props::Serializable
        return false unless cls.instance_method(:recursive_stringify_keys).owner == T::Props::Serializable
        return false unless cls.method(:from_hash).owner == T::Props::Serializable::ClassMethods
        return false unless decorator.method(:from_hash).owner == T::Props::Serializable::DecoratorMethods

        props.each_value do |rules|
          # dont_store props are skipped by both serialize and deserialize; rather
          # than reproduce that asymmetry (and the "changed key matching a
          # dont_store form is silently ignored" rule) we simply delegate.
          return false if rules[:dont_store]
        end

        true
      end

      # Returns [with_source, apply_source] for the fast path, or nil to delegate.
      # Both halves are produced together from a single eligibility decision so the
      # two lazily-defined methods can never disagree about which path is active.
      # `apply_source` is the setter companion: it takes the already-computed
      # per-prop values and does nothing but write them into the fresh copy's ivars
      # (the entry point does all the reading/transforming, running on the old self).
      #
      # The fast path only runs when the round-trip would neither assert on a
      # missing required prop nor deserialize a nil/defaulted value -- those cases
      # (and any error raised while copying) delegate to the faithful
      # `with_existing_hash(..., existing_hash: self.serialize)` so their exact
      # messages, source-context wrapping, and T::Configuration hook firings are
      # produced by the real serialize/deserialize path rather than reproduced.
      def self.fast_sources(decorator, props, defaults)
        return nil unless eligible?(decorator, props)

        required_ivars = []
        compute_parts = []
        set_params = []
        set_assigns = []
        idx = 0

        props.each do |prop, rules|
          # These names are already validated in validate_prop_name; re-check here
          # exactly as SerializerGenerator/DeserializerGenerator do, and delegate
          # rather than emit anything unsafe.
          prop_name = CAN_USE_SYMBOL_NAME ? prop.name : prop.to_s
          return nil unless T::Props::Decorator::SAFE_NAME.match?(prop_name)

          hash_key = rules.fetch(:serialized_form)
          return nil unless T::Props::Decorator::SAFE_NAME.match?(hash_key)

          accessor_key = rules.fetch(:accessor_key)
          ivar_name = CAN_USE_SYMBOL_NAME ? accessor_key.name : accessor_key.to_s
          return nil unless ivar_name.start_with?('@') && T::Props::Decorator::SAFE_ACCESSOR_KEY_NAME.match?(ivar_name)

          type_object = rules.fetch(:type_object)
          underlying = T::Utils::Nilable.get_underlying_type_object(type_object)

          # A nil value on a non-fully-optional prop makes serialize(strict=true)
          # assert (log or raise, per @_required_props_missing_from_deserialize),
          # so the required_guard below delegates rather than reproduce that side
          # effect. That guard also makes the old ivar provably non-nil here, which
          # is why the unchanged arm of a required prop needs no nil check.
          required_ivars << ivar_name unless rules[:fully_optional]

          # CHANGED arm: the from_hash DESERIALIZE transform (without its
          # NoMethodError-rescue wrapper -- any error propagates to the safety net,
          # which delegates so the rescue/soft-assert fires once in real deserialize)
          # applied to the recursively-stringified supplied value. The wrapper below
          # guarantees the supplied value is non-nil and its key is a known form, so
          # the old `val.nil?` guard on this arm was dead and is dropped.
          deserialize_expr = T::Props::Private::SerdeTransform.generate(
            underlying,
            T::Props::Private::SerdeTransform::Mode::DESERIALIZE,
            'val'
          ) || 'val'

          # UNCHANGED arm: the fused `deserialize(serialize(old))` round-trip.
          roundtrip = roundtrip_transform(underlying, '__o')

          value_var = "__wv#{idx}"
          idx += 1
          set_params << value_var
          set_assigns << "#{ivar_name} = #{value_var}"

          # Emit the whole per-prop block as a single interpolation per branch so the
          # source string is built with one allocation, not several (definition-time
          # allocation is a prop_memory hard guard; the shared prefix is repeated in
          # each branch's literal, but only the taken branch allocates). The changed
          # arm deserializes the supplied value; the unchanged arm does an identity
          # round-trip (scalars copy the old value itself -- a fully-optional nil is
          # preserved as-is, a required prop is provably non-nil per the guard) or the
          # fused round-trip on the direct ivar read, nil-guarded only when the prop
          # is fully-optional.
          hk = hash_key.inspect
          compute_parts <<
            if roundtrip.nil?
              "if changed.key?(#{hk})\n  val = changed[#{hk}]\n  #{value_var} = #{deserialize_expr}\nelse\n  #{value_var} = #{ivar_name}\nend"
            elsif rules[:fully_optional]
              "if changed.key?(#{hk})\n  val = changed[#{hk}]\n  #{value_var} = #{deserialize_expr}\nelse\n  __o = #{ivar_name}\n  #{value_var} = __o.nil? ? nil : (#{roundtrip})\nend"
            else
              "if changed.key?(#{hk})\n  val = changed[#{hk}]\n  #{value_var} = #{deserialize_expr}\nelse\n  __o = #{ivar_name}\n  #{value_var} = #{roundtrip}\nend"
            end
        end

        required_guard =
          if required_ivars.empty?
            ''
          else
            <<~RUBY.chomp
              if #{required_ivars.map { |i| "#{i}.nil?" }.join(' || ')}
                  return with_existing_hash(changed_props, existing_hash: self.serialize)
                end
            RUBY
          end

        # The trailing comma keeps the call valid when a (degenerate) propless class
        # produces an empty parameter list: `send(:m, )` is legal and passes no args.
        joined_params = set_params.join(', ')

        with_source = <<~RUBY
          def __t_props_generated_with(changed_props)
            if !changed_props.is_a?(Hash) || defined?(@_extra_props)
              return with_existing_hash(changed_props, existing_hash: self.serialize)
            end
            __forms = self.class.decorator.prop_by_serialized_forms
            changed = {}
            changed_props.each_pair do |__k, __v|
              __k = __k.to_s
              if __v.nil? || !__forms.key?(__k)
                return with_existing_hash(changed_props, existing_hash: self.serialize)
              end
              changed[__k] = recursive_stringify_keys(__v)
            end
            #{required_guard}
            strict = true
            begin
              #{compute_parts.join("\n")}
            rescue StandardError
              return with_existing_hash(changed_props, existing_hash: self.serialize)
            end
            __new = self.class.allocate
            __new.send(:__t_props_generated_with_apply, #{joined_params})
            __new
          end
        RUBY

        apply_source = <<~RUBY
          def __t_props_generated_with_apply(#{joined_params})
            #{set_assigns.join("\n  ")}
            nil
          end
        RUBY

        [with_source, apply_source]
      end

      # Emits an expression equal to `deserialize(serialize(varname))` -- the value
      # an unchanged prop takes in the round-trip -- with the minimum number of
      # intermediate copies. Returns nil for an identity round-trip (assign the old
      # value directly). Mirrors SerdeTransform.generate's structure so it reuses
      # the exact same leaf transforms; the only new behavior is collapsing the two
      # collection passes into one where that is provably equal to the two-step
      # (verified element-wise: same result, class, frozenness, and non-aliasing).
      #
      #   * Array / value-typed Hash: `map`/`transform_values` compose, so the two
      #     passes fuse to one (dup-of-dup becomes a single dup for plain elements).
      #     Element-wise this interleaves the per-element serialize/deserialize, but
      #     the counts are unchanged and any raise delegates.
      #   * Set with a transformed element type, and Hash with transformed keys, are
      #     NOT fused (dedup could change per-element transform counts); they emit
      #     the exact two-step composition instead.
      def self.roundtrip_transform(type, varname)
        case type
        when T::Types::TypedArray
          inner = roundtrip_transform(type.type, 'v')
          inner.nil? ? "#{varname}.dup" : "#{varname}.map {|v| #{inner}}"
        when T::Types::TypedSet
          inner = roundtrip_transform(type.type, 'v')
          inner.nil? ? "#{varname}.dup" : nested_roundtrip_transform(type, varname)
        when T::Types::TypedHash
          keys = roundtrip_transform(type.keys, 'k')
          if keys.nil?
            values = roundtrip_transform(type.values, 'v')
            values.nil? ? "#{varname}.dup" : "#{varname}.transform_values {|v| #{values}}"
          else
            nested_roundtrip_transform(type, varname)
          end
        when T::Types::Simple
          serialize_expr = T::Props::Private::SerdeTransform.generate(
            type, T::Props::Private::SerdeTransform::Mode::SERIALIZE, varname
          )
          if serialize_expr.nil?
            # Identity serialize; the round-trip reduces to the deserialize (nil for
            # a fully-identity type, e.g. `varname.to_f` for Float).
            T::Props::Private::SerdeTransform.generate(
              type, T::Props::Private::SerdeTransform::Mode::DESERIALIZE, varname
            )
          else
            # Leaf serializable/custom-type/deep-clone: nest deserialize over the
            # serialize expression -- the exact composition, no collection to fuse.
            T::Props::Private::SerdeTransform.generate(
              type, T::Props::Private::SerdeTransform::Mode::DESERIALIZE, serialize_expr
            ) || serialize_expr
          end
        when T::Types::Union
          non_nil_type = T::Utils.unwrap_nilable(type)
          if non_nil_type
            inner = roundtrip_transform(non_nil_type, varname)
            inner.nil? ? nil : "#{varname}.nil? ? nil : (#{inner})"
          elsif type.types.all? { |t| identity_roundtrip?(t, varname) }
            nil
          else
            nested_roundtrip_transform(type, varname)
          end
        when T::Types::Enum
          roundtrip_transform(T::Utils.lift_enum(type), varname)
        else
          nested_roundtrip_transform(type, varname)
        end
      end

      # The exact two-step composition `deserialize(serialize(varname))`, emitted
      # verbatim (no fusion) for the shapes where collapsing the passes is not
      # provably equal.
      def self.nested_roundtrip_transform(type, varname)
        serialize_expr = T::Props::Private::SerdeTransform.generate(
          type, T::Props::Private::SerdeTransform::Mode::SERIALIZE, varname
        ) || varname
        T::Props::Private::SerdeTransform.generate(
          type, T::Props::Private::SerdeTransform::Mode::DESERIALIZE, serialize_expr
        ) || serialize_expr
      end

      def self.identity_roundtrip?(type, varname)
        T::Props::Private::SerdeTransform.generate(
          type, T::Props::Private::SerdeTransform::Mode::SERIALIZE, varname
        ).nil? &&
          T::Props::Private::SerdeTransform.generate(
            type, T::Props::Private::SerdeTransform::Mode::DESERIALIZE, varname
          ).nil?
      end
    end
  end
end
