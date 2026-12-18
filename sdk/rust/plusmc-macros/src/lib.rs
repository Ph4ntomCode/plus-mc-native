//! Attribute and export macros for the +MC Rust SDK.
use proc_macro::TokenStream;
use proc_macro2::TokenStream as TokenStream2;
use quote::quote;
use syn::parse::{Parse, ParseStream};
use syn::{parse_macro_input, Attribute, Expr, ImplItem, ItemImpl, LitStr, Meta, Result, Token};

#[derive(Clone, Copy)]
enum Kind {
  Server,
  Client,
}

enum Marker {
  Tick,
  Event(Expr),
  Command { name: LitStr, usage: LitStr },
}

struct CommandArgs {
  name: LitStr,
  usage: LitStr,
}

impl Parse for CommandArgs {
  fn parse(input: ParseStream) -> Result<Self> {
    if input.peek(LitStr) {
      let name: LitStr = input.parse()?;
      input.parse::<Token![,]>()?;
      let usage: LitStr = input.parse()?;
      if input.peek(Token![,]) {
        input.parse::<Token![,]>()?;
      }
      if !input.is_empty() {
        return Err(input.error("expected #[command(\"name\", \"/usage\")]"));
      }
      return Ok(Self { name, usage });
    }
    let mut name = None;
    let mut usage = None;
    while !input.is_empty() {
      let key: syn::Ident = input.parse()?;
      input.parse::<Token![=]>()?;
      let value: LitStr = input.parse()?;
      match key.to_string().as_str() {
        "name" => {
          if name.replace(value).is_some() {
            return Err(syn::Error::new(key.span(), "duplicate command name"));
          }
        }
        "usage" => {
          if usage.replace(value).is_some() {
            return Err(syn::Error::new(key.span(), "duplicate command usage"));
          }
        }
        other => {
          return Err(syn::Error::new(
            key.span(),
            format!("unknown command attribute key `{other}`"),
          ))
        }
      }
      if input.peek(Token![,]) {
        input.parse::<Token![,]>()?;
      }
    }
    Ok(Self {
      name: name.ok_or_else(|| input.error("command attribute needs name = \"...\""))?,
      usage: usage.ok_or_else(|| input.error("command attribute needs usage = \"...\""))?,
    })
  }
}

fn marker_name(attr: &Attribute) -> Option<String> {
  attr
    .path()
    .segments
    .last()
    .map(|segment| segment.ident.to_string())
}

fn take_marker(attr: &Attribute) -> Result<Option<Marker>> {
  match marker_name(attr).as_deref() {
    Some("on_tick") => {
      if !matches!(attr.meta, Meta::Path(_)) {
        return Err(syn::Error::new_spanned(attr, "#[on_tick] takes no arguments"));
      }
      Ok(Some(Marker::Tick))
    }
    Some("on_event") => {
      let event = attr.parse_args::<Expr>()?;
      Ok(Some(Marker::Event(event)))
    }
    Some("command") => {
      let args = attr.parse_args::<CommandArgs>()?;
      Ok(Some(Marker::Command {
        name: args.name,
        usage: args.usage,
      }))
    }
    _ => Ok(None),
  }
}

fn expand(kind: Kind, item: ItemImpl) -> Result<TokenStream2> {
  if item.trait_.is_some() {
    return Err(syn::Error::new_spanned(
      &item,
      "attribute applies to an inherent impl block, not a trait impl",
    ));
  }
  let self_ty = item.self_ty.clone();
  let (impl_generics, _ty_generics, where_clause) = item.generics.split_for_impl();
  let mut cleaned = item.clone();
  let mut markers: Vec<(syn::Ident, Marker)> = Vec::new();
  let mut has_new = false;
  let mut has_enable = false;
  let mut has_disable = false;
  let mut has_unload = false;

  for entry in &mut cleaned.items {
    let ImplItem::Fn(method) = entry else { continue };
    let method_name = method.sig.ident.to_string();
    let mut marker = None;
    let mut attrs = Vec::new();
    for attr in method.attrs.drain(..) {
      if let Some(found) = take_marker(&attr)? {
        if marker.is_some() {
          return Err(syn::Error::new_spanned(
            &attr,
            "a method may carry only one SDK handler attribute",
          ));
        }
        marker = Some(found);
      } else {
        attrs.push(attr);
      }
    }
    method.attrs = attrs;
    if let Some(marker) = marker {
      markers.push((method.sig.ident.clone(), marker));
      continue;
    }
    match method_name.as_str() {
      "new" => has_new = true,
      "enable" => has_enable = true,
      "disable" => has_disable = true,
      "unload" => has_unload = true,
      _ => {}
    }
  }

  if !has_new {
    let guide = match kind {
      Kind::Server => "define `fn new(ctx: &Context) -> Result<Self, String>` inside #[plusmc::server_mod]",
      Kind::Client => "define `fn new(ctx: &Context) -> Result<Self, String>` inside #[plusmc::client_mod]",
    };
    return Err(syn::Error::new_spanned(&self_ty, format!("mod block needs an initializer: {guide}")));
  }

  let (ctx_path, trait_path, tick_event) = match kind {
    Kind::Server => (
      quote!(::plusmc::server::Context),
      quote!(::plusmc::server::ServerMod),
      quote!(::plusmc::abi::PMC_EVENT_TICK),
    ),
    Kind::Client => (
      quote!(::plusmc::client::Context),
      quote!(::plusmc::client::ClientMod),
      quote!(::plusmc::abi::PMC_CLIENT_EVENT_TICK),
    ),
  };

  let mut registrations = Vec::new();
  for (method, marker) in markers {
    match marker {
      Marker::Tick => {
        registrations.push(quote! {
          {
            let module = ::std::sync::Arc::clone(module);
            ctx.on(#tick_event, move |ctx, _event| {
              let mut guard = match ::std::sync::Mutex::lock(&module) {
                ::std::result::Result::Ok(guard) => guard,
                ::std::result::Result::Err(poisoned) => poisoned.into_inner(),
              };
              guard.#method(ctx);
            })?;
          }
        });
      }
      Marker::Event(event) => {
        registrations.push(quote! {
          {
            let module = ::std::sync::Arc::clone(module);
            ctx.on((#event) as u32, move |ctx, event| {
              let mut guard = match ::std::sync::Mutex::lock(&module) {
                ::std::result::Result::Ok(guard) => guard,
                ::std::result::Result::Err(poisoned) => poisoned.into_inner(),
              };
              guard.#method(ctx, event);
            })?;
          }
        });
      }
      Marker::Command { name, usage } => {
        if matches!(kind, Kind::Client) {
          return Err(syn::Error::new_spanned(
            name,
            "#[command] is supported only inside #[plusmc::server_mod]",
          ));
        }
        registrations.push(quote! {
          {
            let module = ::std::sync::Arc::clone(module);
            ctx.command(#name, #usage, move |ctx, command| {
              let mut guard = match ::std::sync::Mutex::lock(&module) {
                ::std::result::Result::Ok(guard) => guard,
                ::std::result::Result::Err(poisoned) => poisoned.into_inner(),
              };
              guard.#method(ctx, command);
            })?;
          }
        });
      }
    }
  }

  let enable_impl = if has_enable {
    quote! {
      fn enable(&mut self, ctx: &#ctx_path) {
        <Self>::enable(self, ctx);
      }
    }
  } else {
    quote! {}
  };
  let disable_impl = if has_disable {
    quote! {
      fn disable(&mut self, ctx: &#ctx_path) {
        <Self>::disable(self, ctx);
      }
    }
  } else {
    quote! {}
  };
  let unload_impl = if has_unload {
    quote! {
      fn unload(&mut self, ctx: &#ctx_path) {
        <Self>::unload(self, ctx);
      }
    }
  } else {
    quote! {}
  };

  let trait_impl = quote! {
    impl #impl_generics #trait_path for #self_ty #where_clause {
      fn new(ctx: &#ctx_path) -> ::std::result::Result<Self, ::std::string::String> {
        <Self>::new(ctx)
      }
      #enable_impl
      #disable_impl
      #unload_impl
      #[doc(hidden)]
      fn __plusmc_register(
        module: &::std::sync::Arc<::std::sync::Mutex<Self>>,
        ctx: &#ctx_path,
      ) -> ::std::result::Result<(), ::std::string::String> {
        #(#registrations)*
        ::std::result::Result::Ok(())
      }
    }
  };

  Ok(quote! {
    #cleaned
    #trait_impl
  })
}

#[proc_macro_attribute]
pub fn server_mod(attr: TokenStream, item: TokenStream) -> TokenStream {
  if !attr.is_empty() {
    return syn::Error::new(proc_macro2::Span::call_site(), "#[server_mod] takes no arguments")
      .to_compile_error()
      .into();
  }
  let item = parse_macro_input!(item as ItemImpl);
  expand(Kind::Server, item)
    .unwrap_or_else(syn::Error::into_compile_error)
    .into()
}

#[proc_macro_attribute]
pub fn client_mod(attr: TokenStream, item: TokenStream) -> TokenStream {
  if !attr.is_empty() {
    return syn::Error::new(proc_macro2::Span::call_site(), "#[client_mod] takes no arguments")
      .to_compile_error()
      .into();
  }
  let item = parse_macro_input!(item as ItemImpl);
  expand(Kind::Client, item)
    .unwrap_or_else(syn::Error::into_compile_error)
    .into()
}

fn misplaced(name: &str) -> TokenStream {
  syn::Error::new(
    proc_macro2::Span::call_site(),
    format!(
      "#[{name}] is a marker inside a #[plusmc::server_mod] or #[plusmc::client_mod] impl block"
    ),
  )
  .to_compile_error()
  .into()
}

#[proc_macro_attribute]
pub fn on_tick(_attr: TokenStream, _item: TokenStream) -> TokenStream {
  misplaced("on_tick")
}

#[proc_macro_attribute]
pub fn on_event(_attr: TokenStream, _item: TokenStream) -> TokenStream {
  misplaced("on_event")
}

#[proc_macro_attribute]
pub fn command(_attr: TokenStream, _item: TokenStream) -> TokenStream {
  misplaced("command")
}
